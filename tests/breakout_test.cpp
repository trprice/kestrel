#include "kestrel/strategy/breakout.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <memory>
#include <vector>

#include "kestrel/backtest/backtest.hpp"
#include "kestrel/backtest/replay_data_source.hpp"
#include "kestrel/config/configuration.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/strategy/runner.hpp"
#include "kestrel/trading/risk_gate.hpp"
#include "kestrel/trading/session_gated_venue.hpp"
#include "kestrel/types/market_hours.hpp"
#include "error_lines.hpp"
#include "gate_close_fakes.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace kestrel::strategy {
namespace {

using backtest::ReplayDataSource;
using kestrel::testing::D;
using types::Side;
using types::Timeframe;

constexpr const char* kSymbol = "BTC/USD";

types::Timestamp Hour(int h) { return types::FromEpochSeconds(h * 3600); }

// Hourly bars from {open, high, low, close}, hour 0 first.
std::shared_ptr<ReplayDataSource> Bars(
    const std::vector<std::array<const char*, 4>>& bars) {
    auto data = std::make_shared<ReplayDataSource>();
    std::vector<types::Bar> series;
    for (std::size_t i = 0; i < bars.size(); ++i) {
        types::Bar bar;
        bar.open_time = Hour(static_cast<int>(i));
        bar.open = D(bars[i][0]);
        bar.high = D(bars[i][1]);
        bar.low = D(bars[i][2]);
        bar.close = D(bars[i][3]);
        series.push_back(bar);
    }
    data->AddBars(kSymbol, Timeframe::kH1, std::move(series));
    data->SetSymbolInfo({kSymbol, D("0.01"), D("0.0001"), D("0.0001"), {}});
    return data;
}

// Hours 0-3 have ranges 4, 3, 5 and 4; hour 4 (range 2, the first bar
// replayed) is an NR4 with high 13 and low 11: trigger 13.01, stop 10.98
// (11 less 10 bps, rounded down), height 2. Then `after`, from hour 5.
std::shared_ptr<ReplayDataSource> Nr4Then(
    std::vector<std::array<const char*, 4>> after) {
    std::vector<std::array<const char*, 4>> bars = {
        {"12", "14", "10", "12"}, {"12", "13", "10", "12"},
        {"12", "15", "10", "12"}, {"12", "14", "10", "12"},
        {"12", "13", "11", "12"},
    };
    bars.insert(bars.end(), after.begin(), after.end());
    return Bars(bars);
}

BreakoutParams Params() {
    BreakoutParams p;
    p.symbol = kSymbol;
    p.quantity = D("1");
    p.timeframe = Timeframe::kH1;
    return p;
}

// Bars mirrored about 25 (each price p is 25 - p, a bar's high its low): a
// setup's break down where the bars given break up.
std::shared_ptr<ReplayDataSource> Mirrored(
    const std::vector<std::array<const char*, 4>>& bars) {
    auto data = std::make_shared<ReplayDataSource>();
    std::vector<types::Bar> series;
    const types::Decimal about = D("25");
    for (std::size_t i = 0; i < bars.size(); ++i) {
        types::Bar bar;
        bar.open_time = Hour(static_cast<int>(i));
        bar.open = about - D(bars[i][0]);
        bar.high = about - D(bars[i][2]);
        bar.low = about - D(bars[i][1]);
        bar.close = about - D(bars[i][3]);
        series.push_back(bar);
    }
    data->AddBars(kSymbol, Timeframe::kH1, std::move(series));
    data->SetSymbolInfo({kSymbol, D("0.01"), D("0.0001"), D("0.0001"), {}});
    return data;
}

// Nr4Then upside down: the NR4's high is 14 and its low 12, so a short
// triggers at 11.99 with its stop at 14.02 (14 and 10 bps, rounded up) and
// its target 2 lower than its entry.
std::shared_ptr<ReplayDataSource> MirroredNr4Then(
    std::vector<std::array<const char*, 4>> after) {
    std::vector<std::array<const char*, 4>> bars = {
        {"12", "14", "10", "12"}, {"12", "13", "10", "12"},
        {"12", "15", "10", "12"}, {"12", "14", "10", "12"},
        {"12", "13", "11", "12"},
    };
    bars.insert(bars.end(), after.begin(), after.end());
    return Mirrored(bars);
}

bool gAllowShort = false;  // the backtests' paper venue shorts

backtest::BacktestOptions Options(int end_hour) {
    backtest::BacktestOptions o;
    o.paper.allow_short = gAllowShort;
    o.start = Hour(4);
    o.end = Hour(end_hour);
    o.paper.slippage = D("0");
    o.paper.maker_fee_rate = D("0");
    o.paper.taker_fee_rate = D("0");
    return o;
}

struct Trade {
    Side side;
    types::Decimal price;
};
std::vector<Trade> Backtest(std::shared_ptr<ReplayDataSource> data,
                            BreakoutParams params, int end_hour = 8) {
    auto result = backtest::RunBacktest(
        data, std::make_unique<Breakout>(std::move(params)), Options(end_hour));
    EXPECT_TRUE(result.has_value()) << result.error().ToString();
    std::vector<Trade> trades;
    if (result) {
        for (const auto& fill : result->fills) {
            trades.push_back({fill.side, fill.price});
        }
    }
    return trades;
}

TEST(Breakout, EntersOnTheBreakAndTakesProfitAtTheTarget) {
    // Hour 5 breaks 13.01 inside the bar; hour 6 closes at 15.2, past the
    // target 13.01 + 2 = 15.01: sold at the next price, hour 7's open.
    const auto trades = Backtest(Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                          {"13.8", "15.5", "13.5", "15.2"},
                                          {"15", "15", "15", "15"}}),
                                 Params());
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].side, Side::kBuy);
    EXPECT_EQ(trades[0].price, D("13.01"));
    EXPECT_EQ(trades[1].side, Side::kSell);
    EXPECT_EQ(trades[1].price, D("15"));
}

TEST(Breakout, TheProtectiveStopSellsBelowTheSetup) {
    // In at 13.01 in hour 5; hour 6 falls through the stop at 10.98.
    const auto trades = Backtest(Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                          {"13", "13.2", "10.5", "11"},
                                          {"11", "11", "11", "11"}}),
                                 Params());
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[1].side, Side::kSell);
    EXPECT_EQ(trades[1].price, D("10.98"));
}

// Fills' quantities, in order.
std::vector<types::Decimal> Quantities(std::shared_ptr<ReplayDataSource> data,
                                       BreakoutParams params) {
    auto result = backtest::RunBacktest(
        data, std::make_unique<Breakout>(std::move(params)), Options(8));
    EXPECT_TRUE(result.has_value()) << result.error().ToString();
    std::vector<types::Decimal> quantities;
    if (result) {
        for (const auto& fill : result->fills) {
            quantities.push_back(fill.quantity);
        }
    }
    return quantities;
}

TEST(Breakout, RiskPerTradeSizesTheEntryFromTheStop) {
    const auto bars = [] {
        return Nr4Then({{"12.5", "14", "12.4", "13.8"},
                        {"13", "13.2", "10.5", "11"},
                        {"11", "11", "11", "11"}});
    };
    // In at 13.01, stop 10.98: 2.03 a unit, so 1 to risk buys 0.4926 (to the
    // lot) and the stop sells the same.
    auto params = Params();
    params.risk_per_trade = D("1");
    EXPECT_EQ(Quantities(bars(), params),
              (std::vector<types::Decimal>{D("0.4926"), D("0.4926")}));
    // 5 would buy 2.46: quantity caps it.
    params.risk_per_trade = D("5");
    EXPECT_EQ(Quantities(bars(), params),
              (std::vector<types::Decimal>{D("1"), D("1")}));
    // Under the venue's minimum: no trade.
    params.risk_per_trade = D("0.0001");
    EXPECT_TRUE(Quantities(bars(), params).empty());
    // A size past what twelve places can hold (more than the account can
    // pay for, so refused) is worked out without overflowing.
    params.quantity = D("1000000000");
    params.risk_per_trade = D("100000000");
    EXPECT_NO_THROW(Quantities(bars(), params));
}

// The bars of RiskPerTradeSizesTheEntryFromTheStop: in at 13.01, stop 10.98,
// 2.03 a unit. The paper account holds 10,000 USD.
std::shared_ptr<ReplayDataSource> RiskBars() {
    return Nr4Then({{"12.5", "14", "12.4", "13.8"},
                    {"13", "13.2", "10.5", "11"},
                    {"11", "11", "11", "11"}});
}

BreakoutParams RiskFractionParams(const char* fraction) {
    auto params = Params();
    params.quantity = D("200");  // high enough not to cap
    params.risk_fraction = D(fraction);
    return params;
}

TEST(Breakout, RiskFractionRisksAShareOfTheBalance) {
    // 0.01 of 10,000 is 100 to risk: 49.261 at 2.03 a unit.
    EXPECT_EQ(Quantities(RiskBars(), RiskFractionParams("0.01")),
              (std::vector<types::Decimal>{D("49.261"), D("49.261")}));
}

TEST(Breakout, RiskFractionRisksAShareOfTheAllocation) {
    // 0.02 of an allocation of 50 is 1 to risk, as risk_per_trade = 1.
    auto params = RiskFractionParams("0.02");
    params.allocation = D("50");
    EXPECT_EQ(Quantities(RiskBars(), params),
              (std::vector<types::Decimal>{D("0.4926"), D("0.4926")}));
}

TEST(Breakout, RiskFractionLeavesRoomForCostsInTheAllocation) {
    // A tight stop: 0.1 of 100 over 0.12 a unit would buy 83.3333, costing
    // far more than the 100 allocated. The entry spends 99 of it instead,
    // leaving room for the fee and slippage: 99 / 12.96 = 7.6388.
    const auto tight = Bars({{"12", "14", "10", "12"},
                             {"12", "13", "10", "12"},
                             {"12", "15", "10", "12"},
                             {"12", "14", "10", "12"},
                             {"12.9", "12.95", "12.86", "12.9"},
                             {"12.9", "13.2", "12.88", "13.1"},
                             {"13.1", "13.1", "13.1", "13.1"}});
    auto params = RiskFractionParams("0.1");
    params.allocation = D("100");
    EXPECT_EQ(Quantities(tight, params),
              (std::vector<types::Decimal>{D("7.6388"), D("7.6388")}));
}

TEST(Breakout, AllocationShrinksOnLossesCapsProfitsAndHandlesShorts) {
    // Two consecutive NR4 setups on a 10,000 USD account with allocation = 50
    // and risk_fraction = 0.1 (first entry risks 5 over 2.03 -> 2.463 units,
    // losing ~5 USD when stopped at 10.98).
    const auto two_losses = Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                     {"13", "13.2", "10.5", "12"},
                                     {"12", "14", "10", "12"},
                                     {"12", "15", "10", "12"},
                                     {"12", "14", "10", "12"},
                                     {"12", "13", "11", "12"},  // 2nd NR4
                                     {"12.5", "14", "12.4", "13.8"},
                                     {"13", "13.2", "10.5", "11"},
                                     {"11", "11", "11", "11"}});
    auto params = RiskFractionParams("0.1");
    params.allocation = D("50");
    auto res = backtest::RunBacktest(
        two_losses, std::make_unique<Breakout>(params), Options(14));
    ASSERT_TRUE(res.has_value()) << res.error().ToString();
    ASSERT_EQ(res->fills.size(), 4u);
    EXPECT_EQ(res->fills[0].quantity, D("2.463"));
    // Trade 1 lost 2.463 x 2.03 = 4.99989 -> remaining allocation = 45.00011 ->
    // 0.1 * 45.00011 / 2.03 = 2.2167 (strictly smaller than 2.463, not refilled
    // from the 10,000 USD account).
    EXPECT_EQ(res->fills[2].quantity, D("2.2167"));

    // After a winning first trade (+4.90137 profit), Trade 2 is still capped at
    // allocation = 50 (2.463 units, not raised by the profit).
    const auto win_then_nr4 = Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                       {"13.8", "15.5", "13.5", "15.2"},
                                       {"15", "16", "11", "12"},
                                       {"12", "15", "10", "12"},
                                       {"12", "14", "10", "12"},
                                       {"12", "13", "11", "12"},  // 2nd NR4
                                       {"12.5", "14", "12.4", "13.8"},
                                       {"13", "13.2", "10.5", "11"},
                                       {"11", "11", "11", "11"}});
    auto win_res = backtest::RunBacktest(
        win_then_nr4, std::make_unique<Breakout>(params), Options(14));
    ASSERT_TRUE(win_res.has_value()) << win_res.error().ToString();
    ASSERT_EQ(win_res->fills.size(), 4u);
    EXPECT_EQ(win_res->fills[0].quantity, D("2.463"));
    EXPECT_EQ(win_res->fills[2].quantity, D("2.463"));

    // Exhausted allocation (entry + 2% taker fee + target exit at 0.01 open
    // loses > 10 USD allocated): next NR4 logs no remaining allocation and arms
    // nothing.
    const auto wiped = Bars({{"12", "14", "10", "12"},
                             {"12", "13", "10", "12"},
                             {"12", "15", "10", "12"},
                             {"12", "14", "10", "12"},
                             {"12.9", "12.95", "12.86", "12.9"},
                             {"12.9", "13.2", "12.88", "13.1"},
                             {"0.01", "0.02", "0.01", "0.01"},  // 0.01 open
                             {"12", "14", "10", "12"},
                             {"12", "15", "10", "12"},
                             {"12", "14", "10", "12"},
                             {"12", "13", "11", "12"},  // 2nd NR4
                             {"12.5", "14", "12.4", "13.8"},
                             {"13.8", "14", "13.5", "13.8"}});
    auto tiny = RiskFractionParams("0.1");
    tiny.allocation = D("10");
    auto wiped_opts = Options(14);
    wiped_opts.paper.taker_fee_rate = D("0.02");
    auto wiped_res = backtest::RunBacktest(
        wiped, std::make_unique<Breakout>(tiny), wiped_opts);
    ASSERT_TRUE(wiped_res.has_value()) << wiped_res.error().ToString();
    ASSERT_EQ(wiped_res->fills.size(), 2u);  // Trade 2 skipped (0 remaining)

    // Short breakout (`direction = kShort`) with `allocation = 50` shrinks
    // remaining allocation after a losing short cover just like a long.
    const auto two_short_losses =
        Nr4Then({{"11.5", "11.6", "10", "10.2"},
                 {"11", "13.5", "10.8", "12"},  // stop at 13.02
                 {"12", "14", "10", "12"},
                 {"12", "15", "10", "12"},
                 {"12", "14", "10", "12"},
                 {"12", "13", "11", "12"},  // 2nd NR4
                 {"11.5", "11.6", "10", "10.2"},
                 {"11", "13.5", "10.8", "12"},
                 {"12", "12", "12", "12"}});
    auto short_params = RiskFractionParams("0.1");
    short_params.direction = BreakoutParams::Direction::kShort;
    short_params.allocation = D("50");
    auto short_opts = Options(14);
    short_opts.paper.allow_short = true;
    auto short_res = backtest::RunBacktest(
        two_short_losses, std::make_unique<Breakout>(short_params), short_opts);
    ASSERT_TRUE(short_res.has_value()) << short_res.error().ToString();
    ASSERT_EQ(short_res->fills.size(), 4u);
    EXPECT_EQ(short_res->fills[0].quantity, D("2.463"));
    EXPECT_EQ(short_res->fills[2].quantity, D("2.2167"));

    // Stop-and-reverse (`reverse = true`) with `allocation = 50`: when the
    // initial long stops out for ~5 USD loss, the immediate short reversal
    // inside OnFill sizes from remaining allocation (~45 USD), not 50 USD.
    auto rev_params = params;
    rev_params.reverse = true;
    auto rev_opts = Options(8);
    rev_opts.paper.allow_short = true;
    auto rev_res = backtest::RunBacktest(
        RiskBars(), std::make_unique<Breakout>(rev_params), rev_opts);
    ASSERT_TRUE(rev_res.has_value()) << rev_res.error().ToString();
    ASSERT_GE(rev_res->fills.size(), 3u);
    EXPECT_EQ(rev_res->fills[0].side, Side::kBuy);
    EXPECT_EQ(rev_res->fills[0].quantity, D("2.463"));
    EXPECT_EQ(rev_res->fills[1].side, Side::kSell);  // long stop
    EXPECT_EQ(rev_res->fills[2].side, Side::kSell);  // short reversal entry
    // Reversal enters at 10.98 with stop at 13.02 (distance 2.04):
    // 0.1 * 45.00011 / 2.04 = 2.2058 (strictly smaller than 0.1 * 50 / 2.04 =
    // 2.4509).
    EXPECT_EQ(rev_res->fills[2].quantity, D("2.2058"));
}

TEST(Breakout, AnUntriggeredEntryExpires) {
    // Hour 5 never reaches 13.01 (and, wide, is no new setup); hour 6 would
    // have, but the entry was cancelled at hour 5's close.
    const auto trades = Backtest(Nr4Then({{"12", "12.9", "9", "12"},
                                          {"12", "14", "11.5", "13.5"},
                                          {"13", "13", "13", "13"}}),
                                 Params());
    EXPECT_TRUE(trades.empty());
}

TEST(Breakout, ConfirmingClosesBuyAtMarketAfterThem) {
    auto params = Params();
    params.confirm = BreakoutParams::Confirm::kCloses;
    params.confirm_closes = 2;
    // Closes above 13.01 in hours 5 and 6: bought at hour 6's close, 13.6.
    const auto trades = Backtest(Nr4Then({{"12.5", "13.6", "12.4", "13.5"},
                                          {"13.5", "13.8", "13.2", "13.6"},
                                          {"13.6", "13.6", "13.6", "13.6"}}),
                                 params);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].side, Side::kBuy);
    EXPECT_EQ(trades[0].price, D("13.6"));
}

TEST(Breakout, APercentConfirmationRaisesTheTrigger) {
    auto params = Params();
    params.confirm = BreakoutParams::Confirm::kPercent;
    params.confirm_percent = D("5");  // 13 * 1.05 = 13.65
    const auto trades = Backtest(Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                          {"13.8", "13.8", "13.8", "13.8"}}),
                                 params);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].price, D("13.65"));
}

TEST(Breakout, TheTrendFilterKeepsItOutBelowTheAverage) {
    auto params = Params();
    params.trend_sma = 3;  // the setup bar closes at 12, the average is 12
    const auto trades = Backtest(Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                          {"13.8", "13.8", "13.8", "13.8"}}),
                                 params);
    EXPECT_TRUE(trades.empty());
}

TEST(Breakout, ExitsAfterMaxHoldBars) {
    auto params = Params();
    params.target_multiple = D("0");
    params.max_hold_bars = 1;
    const auto trades = Backtest(Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                          {"13.8", "14", "13.5", "13.9"},
                                          {"14", "14", "14", "14"}}),
                                 params);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[1].side, Side::kSell);
    EXPECT_EQ(trades[1].price, D("14"));  // after hour 6: hour 7's open
}

// The backtest fills a stop crossed on the way to the high, or gapped
// through at the open, at the bar's open time: that bar is still the one the
// entry filled inside, so it is not counted, as with a stop crossed later.
TEST(Breakout, MaxHoldBarsSkipsAnEntryBarFilledAtItsOpen) {
    auto params = Params();
    params.target_multiple = D("0");
    params.max_hold_bars = 1;
    for (const std::array<const char*, 4> entry_bar :
         {std::array<const char*, 4>{"12.9", "13.6", "12", "13.2"},     // high
          std::array<const char*, 4>{"13.5", "14", "13.4", "13.8"}}) {  // gap
        const auto trades = Backtest(Nr4Then({entry_bar,
                                              {"13.8", "14", "13.5", "13.9"},
                                              {"14", "14", "14", "14"}}),
                                     params);
        ASSERT_EQ(trades.size(), 2u) << entry_bar[0];
        EXPECT_EQ(trades[1].side, Side::kSell);
        EXPECT_EQ(trades[1].price, D("14")) << entry_bar[0];  // hour 7's open
    }
}

TEST(Breakout, RangeSetupBreaksTheLastBarsHigh) {
    auto params = Params();
    params.setup = BreakoutParams::Setup::kRange;
    params.range_bars = 3;
    params.target_multiple = D("0");
    // Hours 2-4's high is 15: the buy-stop sits at 15.01.
    const auto trades = Backtest(Nr4Then({{"12.5", "15.5", "12.4", "15.2"},
                                          {"15.2", "15.2", "15.2", "15.2"}}),
                                 params);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].price, D("15.01"));
}

// A market open from 04:30 to 06:30 UTC on 1970-01-01 only.
class Session : public types::TradingCalendar {
   public:
    std::optional<types::TradingDay> On(
        std::chrono::year_month_day date) const override {
        if (date != std::chrono::year_month_day{std::chrono::sys_days{}}) {
            return std::nullopt;
        }
        const auto open = Hour(4) + std::chrono::minutes(30);
        const auto close = Hour(6) + std::chrono::minutes(30);
        return types::TradingDay{open, open, close, close};
    }
    std::chrono::year_month_day DateAt(types::Timestamp t) const override {
        return std::chrono::year_month_day{
            std::chrono::floor<std::chrono::days>(t)};
    }
};

TEST(Breakout, FlattensBeforeTheCloseWhenAsked) {
    auto params = Params();
    params.flatten_at_close = true;
    params.target_multiple = D("0");
    auto data = Nr4Then({{"12.5", "14", "12.4", "13.8"},
                         {"13.8", "14", "13.5", "13.9"},
                         {"14", "14", "14", "14"}});
    data->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<Session>(), false));
    auto result = backtest::RunBacktest(
        data, std::make_unique<Breakout>(params), Options(8));
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 2u);
    EXPECT_EQ(result->fills[1].side, Side::kSell);
    // At the closing hook, 5 minutes before 06:30.
    EXPECT_EQ(result->fills[1].time, Hour(6) + std::chrono::minutes(25));
    // Hour 6 is walked only to the 06:30 close, a leg every 10 minutes:
    // 13.8 at 06:00, 14 at 06:10, 13.5 at 06:20, so the hook sells at 13.5.
    EXPECT_EQ(result->fills[1].price, D("13.5"));
}

// A market open from 04:30 to 06:30 UTC every day.
class DailySession : public types::TradingCalendar {
   public:
    std::optional<types::TradingDay> On(
        std::chrono::year_month_day date) const override {
        const types::Timestamp day{std::chrono::sys_days{date}};
        const auto open = day + std::chrono::minutes(4 * 60 + 30);
        const auto close = day + std::chrono::minutes(6 * 60 + 30);
        return types::TradingDay{open, open, close, close};
    }
    std::chrono::year_month_day DateAt(types::Timestamp t) const override {
        return std::chrono::year_month_day{
            std::chrono::floor<std::chrono::days>(t)};
    }
};

// Hour 6's bar reaches the target but closes at 07:00, after the market:
// the due exit is remembered (the stop resting overnight) and sells at the
// next session's open (04:30 the next day), even when that bar closes below
// the target.
TEST(Breakout, ATargetReachedAfterTheCloseExitsInTheNextSession) {
    std::vector<std::array<const char*, 4>> after = {
        {"12.5", "14", "12.4", "13.8"}, {"13.8", "15.5", "13.5", "15.2"}};
    for (int h = 7; h <= 29; ++h) {
        after.push_back({"14.5", "14.6", "14.4", "14.5"});
    }
    auto data = Nr4Then(after);
    data->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<DailySession>(), false));
    auto result = backtest::RunBacktest(
        data, std::make_unique<Breakout>(Params()), Options(30));
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 2u);
    EXPECT_EQ(result->fills[0].price, D("13.01"));
    EXPECT_EQ(result->fills[1].side, Side::kSell);
    EXPECT_EQ(result->fills[1].time, Hour(28) + std::chrono::minutes(30));
    EXPECT_EQ(result->fills[1].price, D("14.5"));
}

BreakoutParams Throwback() {
    auto params = Params();
    params.entry = BreakoutParams::Entry::kThrowback;
    params.throwback_bars = 2;
    return params;
}

TEST(Breakout, AThrowbackBuysTheBrokenLevelAsAMaker) {
    // Hour 5 closes at 13.8, above the trigger 13.01: a limit at the setup's
    // high, 13. Hour 6 comes back to 12.9: bought at 13, a maker. Hour 7
    // closes at 15.2, past the target 13 + 2 = 15: sold at hour 8's open.
    auto result = backtest::RunBacktest(
        Nr4Then({{"12.5", "14", "12.4", "13.8"},
                 {"13.8", "14.2", "12.9", "14"},
                 {"14", "15.5", "14", "15.2"},
                 {"15.1", "15.1", "15.1", "15.1"}}),
        std::make_unique<Breakout>(Throwback()), Options(9));
    ASSERT_TRUE(result.has_value()) << result.error().ToString();
    ASSERT_EQ(result->fills.size(), 2u);
    EXPECT_EQ(result->fills[0].side, Side::kBuy);
    EXPECT_EQ(result->fills[0].price, D("13"));
    EXPECT_EQ(result->fills[0].liquidity, types::Liquidity::kMaker);
    EXPECT_EQ(result->fills[1].side, Side::kSell);
    EXPECT_EQ(result->fills[1].price, D("15.1"));
}

TEST(Breakout, ABreakoutThatNeverLooksBackIsMissed) {
    // The limit at 13 rests through hours 6 and 7, which stay above it, and
    // is cancelled; hour 8 comes back to 13 too late.
    const auto trades = Backtest(Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                          {"13.8", "15", "13.5", "14.5"},
                                          {"14.5", "15", "14.2", "14.8"},
                                          {"14.8", "14.8", "13", "13.5"}}),
                                 Throwback(), 9);
    EXPECT_TRUE(trades.empty());
}

TEST(Breakout, AThrowbackNeedsACloseAboveTheTrigger) {
    // Hour 5 trades through 13.01 but closes back below it: no breakout,
    // so nothing rests for hour 6's dip to 13.
    const auto trades = Backtest(Nr4Then({{"12.5", "14", "12.4", "12.8"},
                                          {"12.8", "13.5", "12.5", "13.2"},
                                          {"13.2", "13.5", "13", "13.4"}}),
                                 Throwback());
    EXPECT_TRUE(trades.empty());
}

// Drives the strategy directly against a RecordingVenue, for the venue
// answers a paper venue never gives: partial fills, failed cancels, fills
// crossing cancels.
class FakeContext : public Context {
   public:
    FakeContext() {
        // The NR4 setup of Nr4Then: trigger 13.01, stop 10.98, height 2.
        for (const auto& b : std::vector<std::array<const char*, 4>>{
                 {"12", "14", "10", "12"},
                 {"12", "13", "10", "12"},
                 {"12", "15", "10", "12"},
                 {"12", "14", "10", "12"},
                 {"12", "13", "11", "12"}}) {
            Add(b);
        }
    }
    types::Timestamp Now() const override { return bars.back().open_time; }
    trading::TradingVenue& Venue() override { return venue; }
    types::Result<types::SymbolInfo> SymbolInfo(const types::Symbol&) override {
        return types::SymbolInfo{
            kSymbol, D("0.01"), D("0.0001"), D("0.0001"), {}};
    }
    std::span<const types::Bar> Bars(const types::Symbol&,
                                     Timeframe) const override {
        return bars;
    }
    const types::Bar& Add(std::array<const char*, 4> b) {
        types::Bar bar;
        bar.open_time = Hour(static_cast<int>(bars.size()));
        bar.open = D(b[0]);
        bar.high = D(b[1]);
        bar.low = D(b[2]);
        bar.close = D(b[3]);
        bars.push_back(bar);
        return bars.back();
    }

    const LogContext& Log() const override { return log; }
    bool MarketOpen() const override { return open; }
    void TrackOrder(const types::OrderStatus& order) override {
        tracked_orders.push_back(order.order_id);
    }

    kestrel::testing::RecordingVenue venue;
    std::vector<types::Bar> bars;
    std::vector<std::string> tracked_orders;
    bool open = true;
    LogContext log;
};

// Feeds the newest bar, or `next` added first.
void Feed(Breakout& strategy, FakeContext& context) {
    strategy.OnBar(context, kSymbol, Timeframe::kH1, context.bars.back());
}
void Feed(Breakout& strategy, FakeContext& context,
          std::array<const char*, 4> next) {
    strategy.OnBar(context, kSymbol, Timeframe::kH1, context.Add(next));
}

types::Fill FillOf(const char* order_id, Side side, const char* quantity,
                   const char* price) {
    types::Fill fill;
    fill.order_id = order_id;
    fill.symbol = kSymbol;
    fill.side = side;
    fill.quantity = D(quantity);
    fill.price = D(price);
    fill.time = Hour(5);
    return fill;
}

constexpr std::array<const char*, 4> kQuietBar = {"12", "12.5", "11.5", "12"};

// Arming is logged: a resting stop entry is otherwise invisible until it
// fills.
TEST(Breakout, LogsTheArmedEntry) {
    std::vector<std::string> lines;
    Breakout strategy(Params());
    FakeContext context;
    context.log = LogContext(
        "breakout", [&](LogContext::Level level, std::string_view line) {
            if (level == LogContext::Level::kInfo) {
                lines.emplace_back(line);
            }
        });
    Feed(strategy, context);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0],
              "breakout symbol=BTC/USD: armed: long 1 on a stop at 13.01 "
              "(order order-1); stop 10.98, for 1 bar");
}

// So is the way out: a stop resting on the venue fills with nothing else
// said, and a later setup would arm as if no trade had been.
TEST(Breakout, LogsWhichOrderClosedTheTrade) {
    std::vector<std::string> lines;
    Breakout strategy(Params());
    FakeContext context;
    context.log = LogContext(
        "breakout", [&](LogContext::Level level, std::string_view line) {
            if (level == LogContext::Level::kInfo) {
                lines.emplace_back(line);
            }
        });
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    // The stop (order-2) sells in two parts: said once, at the last.
    strategy.OnFill(context, FillOf("order-2", Side::kSell, "0.4", "10.98"));
    ASSERT_EQ(lines.size(), 2u);  // armed, long
    strategy.OnFill(context, FillOf("order-2", Side::kSell, "0.6", "10.9"));
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_EQ(lines[2],
              "breakout symbol=BTC/USD: long closed by the protective stop at "
              "10.9; entered at 13.01");

    // An order the strategy does not know (the risk gate's close, say) is
    // named by its ID.
    lines.clear();
    Feed(strategy, context, {"12", "14", "10", "12"});
    Feed(strategy, context, {"12", "13", "10", "12"});
    Feed(strategy, context, {"12", "15", "10", "12"});
    Feed(strategy, context, {"12", "13", "11", "12"});  // armed: order-3
    strategy.OnFill(context, FillOf("order-3", Side::kBuy, "1", "13.01"));
    strategy.OnFill(context, FillOf("gate-1", Side::kSell, "1", "12"));
    ASSERT_FALSE(lines.empty());
    EXPECT_EQ(lines.back(),
              "breakout symbol=BTC/USD: long closed by order gate-1 at 12; "
              "entered at 13.01");

    // A resting target that fills in several parts (its cancel after the
    // first finds it already filled) is cancelled only once, ignores the
    // stop's expiry in between, and is still named as the target on the last.
    lines.clear();
    auto resting = Params();
    resting.resting_target = true;
    Breakout with_target(resting);
    FakeContext oco_context;
    oco_context.venue.oco = true;
    oco_context.venue.cancel_result = trading::CancelOutcome::kAlreadyFilled;
    oco_context.log = context.log;
    Feed(with_target, oco_context);
    with_target.OnFill(oco_context,
                       FillOf("order-1", Side::kBuy, "1", "13.01"));
    with_target.OnFill(oco_context,
                       FillOf("order-2", Side::kSell, "0.3", "15.01"));
    types::OrderStatus stop;
    stop.order_id = "order-3";
    stop.state = types::OrderState::kExpired;
    with_target.OnOrderUpdate(oco_context, stop);
    with_target.OnFill(oco_context,
                       FillOf("order-2", Side::kSell, "0.3", "15.01"));
    with_target.OnFill(oco_context,
                       FillOf("order-2", Side::kSell, "0.4", "15.01"));
    EXPECT_EQ(oco_context.venue.cancels, std::vector<std::string>{"order-2"});
    EXPECT_EQ(oco_context.venue.orders.size(), 3u);  // no market exit placed
    ASSERT_FALSE(lines.empty());
    EXPECT_EQ(lines.back(),
              "breakout symbol=BTC/USD: long closed by the target at 15.01; "
              "entered at 13.01");
}

TEST(Breakout, LogsAnExitAndATargetFilledAfterItsStopExpired) {
    std::vector<std::string> lines;
    const LogContext log("breakout",
                         [&](LogContext::Level level, std::string_view line) {
                             if (level == LogContext::Level::kInfo) {
                                 lines.emplace_back(line);
                             }
                         });
    // Held past max_hold_bars: sold at market, named as the exit.
    auto params = Params();
    params.target_multiple = D("0");
    params.max_hold_bars = 1;
    Breakout strategy(params);
    FakeContext context;
    context.log = log;
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context);  // armed: order-1
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    Feed(strategy, context, {"13", "13.5", "12.5", "13.2"});  // the entry bar
    ASSERT_EQ(context.venue.orders.size(), 2u);               // entry, stop
    Feed(strategy, context, kQuietBar);  // a whole bar: held long enough
    ASSERT_EQ(context.venue.orders.size(), 3u);  // entry, stop, exit
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kMarket);
    strategy.OnFill(context, FillOf("order-3", Side::kSell, "1", "13.2"));
    ASSERT_FALSE(lines.empty());
    EXPECT_EQ(lines.back(),
              "breakout symbol=BTC/USD: long closed by the exit at 13.2; "
              "entered at 13.01");

    // The pair's stop (order-3) reported expired before the target's
    // (order-2) fill: still named as the target.
    lines.clear();
    auto resting = Params();
    resting.resting_target = true;
    Breakout with_target(resting);
    FakeContext oco_context;
    oco_context.venue.oco = true;
    oco_context.log = log;
    Feed(with_target, oco_context);
    with_target.OnFill(oco_context,
                       FillOf("order-1", Side::kBuy, "1", "13.01"));
    types::OrderStatus stop;
    stop.order_id = "order-3";
    stop.state = types::OrderState::kExpired;
    with_target.OnOrderUpdate(oco_context, stop);
    with_target.OnFill(oco_context,
                       FillOf("order-2", Side::kSell, "1", "15.01"));
    ASSERT_FALSE(lines.empty());
    EXPECT_EQ(lines.back(),
              "breakout symbol=BTC/USD: long closed by the target at 15.01; "
              "entered at 13.01");
}

// The stop raised to breakeven (13.01) on a close of 15.1 is refused (as a
// venue refuses a sell-stop above the price): sold at market instead.
TEST(Breakout, ARefusedRaisedStopSellsAtMarket) {
    auto params = Params();
    params.target_multiple = D("0");
    params.breakeven_r = D("1");
    Breakout strategy(params);
    FakeContext context;
    Feed(strategy, context);  // armed: order-1
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);  // the stop at 10.98
    context.venue.reject_type = types::OrderType::kStop;
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context, {"13.8", "15.5", "13.5", "15.1"});
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-2"});
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kMarket);
}

// A stop that could not be placed again, after a close through its level,
// is a market sell, not a stop the venue would refuse.
TEST(Breakout, AMissingStopAfterACloseThroughItSellsAtMarket) {
    auto params = Params();
    params.target_multiple = D("0");
    Breakout strategy(params);
    FakeContext context;
    Feed(strategy, context);
    context.venue.reject_type = types::OrderType::kStop;
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.venue.orders.size(), 1u);  // the stop was refused
    context.venue.reject_type.reset();
    Feed(strategy, context, {"12", "12", "10.5", "10.9"});  // below 10.98
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kMarket);
}

// Binance.US takes a buy's fee in the coin: the entry is complete at the
// quantity filled, but the stop and the exit are for what is left, rounded
// down to the lot.
TEST(Breakout, AFeeInTheCoinIsTakenOffTheStopAndTheExit) {
    auto params = Params();
    params.target_multiple = D("0");
    params.max_hold_bars = 1;
    Breakout strategy(params);
    FakeContext context;
    Feed(strategy, context);  // armed: order-1
    auto part = FillOf("order-1", Side::kBuy, "0.5", "13.01");
    part.fee = D("0.0005");
    part.fee_asset = "BTC";
    strategy.OnFill(context, part);
    ASSERT_EQ(context.venue.orders.size(), 1u);  // not all bought yet
    part.fee = D("0.00055");
    strategy.OnFill(context, part);
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[1].quantity, D("0.9989"));  // 0.99895

    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context, kQuietBar);  // the entry bar
    ASSERT_EQ(context.venue.orders.size(), 2u);
    Feed(strategy, context, kQuietBar);  // held long enough
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[2].quantity, D("0.9989"));
}

TEST(Breakout, BarsWithoutVolumeNeverConfirm) {
    auto params = Params();
    params.confirm = BreakoutParams::Confirm::kCloses;
    params.confirm_closes = 1;
    params.volume_ratio = D("2");
    params.volume_bars = 3;
    Breakout strategy(params);
    FakeContext context;      // no volume anywhere
    Feed(strategy, context);  // the NR4: watching
    Feed(strategy, context, {"12.5", "13.5", "12.4", "13.2"});
    EXPECT_TRUE(context.venue.orders.empty());
}

TEST(Breakout, APartlyFilledEntryThatExpiresIsHeldWithAStop) {
    Breakout strategy(Params());
    FakeContext context;
    Feed(strategy, context);  // armed: order-1
    ASSERT_EQ(context.venue.orders.size(), 1u);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "0.4", "13.01"));
    context.venue.cancel_result = trading::CancelOutcome::kAlreadyClosed;
    Feed(strategy, context, kQuietBar);  // expires
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-1"});
    ASSERT_EQ(context.venue.orders.size(), 2u);
    const auto& stop = context.venue.orders[1];
    EXPECT_EQ(stop.side, Side::kSell);
    EXPECT_EQ(stop.type, types::OrderType::kStop);
    EXPECT_EQ(stop.quantity, D("0.4"));
    EXPECT_EQ(stop.stop_price, D("10.98"));
}

TEST(Breakout, AnEntryClosingPartlyFilledIsHeldWithAStop) {
    Breakout strategy(Params());
    FakeContext context;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "0.4", "13.01"));
    types::OrderStatus status;
    status.order_id = "order-1";
    status.state = types::OrderState::kExpired;
    status.filled_quantity = D("0.4");
    strategy.OnOrderUpdate(context, status);
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].quantity, D("0.4"));
}

TEST(Breakout, AFailedCancelKeepsTheEntryArmedAndTriesAgain) {
    Breakout strategy(Params());
    FakeContext context;
    Feed(strategy, context);
    // RecordingVenue's default: the cancel fails.
    Feed(strategy, context, kQuietBar);
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.cancels,
              (std::vector<std::string>{"order-1", "order-1"}));
    ASSERT_EQ(context.venue.orders.size(), 1u);  // no new setup meanwhile
    // It was live after all: its fill is protected.
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[1].quantity, D("1"));
}

TEST(Breakout, ALateEntryFillResizesTheStop) {
    Breakout strategy(Params());
    FakeContext context;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "0.4", "13.01"));
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context, kQuietBar);  // long 0.4, stop order-2
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "0.6", "13.01"));
    EXPECT_EQ(context.venue.cancels,
              (std::vector<std::string>{"order-1", "order-2"}));
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[2].quantity, D("1"));
}

TEST(Breakout, TheStopSellingOutCancelsAnExitStillOut) {
    Breakout strategy(Params());
    FakeContext context;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    // Closes past the target 15.01: the stop (order-2) cancelled, the exit
    // (order-3) sent.
    Feed(strategy, context, {"13", "15.5", "13", "15.2"});
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kMarket);
    // The stop's cancel had not landed: it sells out first.
    strategy.OnFill(context, FillOf("order-2", Side::kSell, "1", "10.98"));
    EXPECT_EQ(context.venue.cancels,
              (std::vector<std::string>{"order-2", "order-3"}));
    // Flat again: the next setup arms.
    Feed(strategy, context, {"12", "14", "10", "12"});
    Feed(strategy, context, {"12", "13", "10", "12"});
    Feed(strategy, context, {"12", "15", "10", "12"});
    Feed(strategy, context, {"12", "13", "11", "12"});
    EXPECT_EQ(context.venue.orders.size(), 4u);
}

TEST(Breakout, AFailedCancelIsRetriedEachBarUntilItLands) {
    Breakout strategy(Params());
    FakeContext context;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context, {"13", "15.5", "13", "15.2"});  // exit order-3
    // The stop sells out first, and the exit's cancel fails.
    context.venue.cancel_error = types::ErrorCategory::kNetwork;
    strategy.OnFill(context, FillOf("order-2", Side::kSell, "1", "10.98"));
    ASSERT_EQ(context.venue.cancels.back(), "order-3");
    Feed(strategy, context, kQuietBar);  // still failing
    EXPECT_EQ(std::ranges::count(context.venue.cancels, "order-3"), 2);
    context.venue.cancel_error.reset();
    context.venue.cancel_result = trading::CancelOutcome::kAlreadyClosed;
    Feed(strategy, context, kQuietBar);  // lands
    Feed(strategy, context, kQuietBar);  // and is not tried again
    EXPECT_EQ(std::ranges::count(context.venue.cancels, "order-3"), 3);
    // Its late fill belongs to the trade before: not counted.
    strategy.OnFill(context, FillOf("order-3", Side::kSell, "1", "15"));
}

TEST(Breakout, ABuyWhileFlatIsNotCountedInTheNextTrade) {
    Breakout strategy(Params());
    FakeContext context;
    strategy.OnFill(context, FillOf("elsewhere", Side::kBuy, "0.5", "12"));
    Feed(strategy, context);  // arms the entry, order-1
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].quantity, D("1"));  // the stop
}

TEST(Breakout, ARestingTargetSellsWhereThePriceReachesIt) {
    // As EntersOnTheBreakAndTakesProfitAtTheTarget, but the target rests:
    // sold at 15.01 inside hour 6, not at hour 7's open.
    auto params = Params();
    params.resting_target = true;
    const auto trades = Backtest(Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                          {"13.8", "15.5", "13.5", "15.2"},
                                          {"15", "15", "15", "15"}}),
                                 params);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[1].side, Side::kSell);
    EXPECT_EQ(trades[1].price, D("15.01"));
}

TEST(Breakout, ARestingTargetIsPairedWithTheStop) {
    auto params = Params();
    params.resting_target = true;
    Breakout strategy(params);
    FakeContext context;
    context.venue.oco = true;
    Feed(strategy, context);  // armed: order-1
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.venue.ocos.size(), 1u);
    EXPECT_EQ(context.venue.ocos[0].side, Side::kSell);
    EXPECT_EQ(context.venue.ocos[0].quantity, D("1"));
    EXPECT_EQ(context.venue.ocos[0].limit_price, D("15.01"));
    EXPECT_EQ(context.venue.ocos[0].stop_price, D("10.98"));
    // A close past the target sells nothing more: the limit is there.
    Feed(strategy, context, {"13", "15.5", "13", "15.2"});
    EXPECT_EQ(context.venue.orders.size(), 3u);  // entry, limit, stop
    EXPECT_TRUE(context.venue.cancels.empty());
    // The limit (order-2) fills: flat, the stop (order-3) taken down.
    context.venue.cancel_result = trading::CancelOutcome::kAlreadyClosed;
    strategy.OnFill(context, FillOf("order-2", Side::kSell, "1", "15.01"));
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-3"});
    Feed(strategy, context, {"12", "14", "10", "12"});
    Feed(strategy, context, {"12", "13", "10", "12"});
    Feed(strategy, context, {"12", "15", "10", "12"});
    Feed(strategy, context, {"12", "13", "11", "12"});
    ASSERT_EQ(context.venue.orders.size(), 4u);  // the next setup armed
    EXPECT_EQ(context.venue.orders[3].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[3].type, types::OrderType::kStop);
}

TEST(Breakout, ARestingTargetWithoutPairsFallsBackToTheClose) {
    auto params = Params();
    params.resting_target = true;
    Breakout strategy(params);
    FakeContext context;  // RecordingVenue has no OCO by default
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kStop);
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context, {"13", "15.5", "13", "15.2"});
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kMarket);
}

TEST(Breakout, ATargetFilledInPartSellsTheRestAtMarket) {
    auto params = Params();
    params.resting_target = true;
    Breakout strategy(params);
    FakeContext context;
    context.venue.oco = true;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    // The limit (order-2) sells 0.4: the pair is taken down at once and the
    // rest sold, whether or not the venue has closed the stop (order-3) yet.
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    strategy.OnFill(context, FillOf("order-2", Side::kSell, "0.4", "15.01"));
    EXPECT_EQ(context.venue.cancels,
              (std::vector<std::string>{"order-2", "order-3"}));
    ASSERT_EQ(context.venue.orders.size(), 4u);
    EXPECT_EQ(context.venue.orders[3].type, types::OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[3].quantity, D("0.6"));
    // The stop's expiry, arriving after, changes nothing.
    types::OrderStatus stop;
    stop.order_id = "order-3";
    stop.state = types::OrderState::kExpired;
    strategy.OnOrderUpdate(context, stop);
    EXPECT_EQ(context.venue.orders.size(), 4u);
}

TEST(Breakout, ARefusedPairFallsBackToAStopAtOnce) {
    auto params = Params();
    params.resting_target = true;
    Breakout strategy(params);
    FakeContext context;
    context.venue.oco = true;
    context.venue.oco_error = types::ErrorCategory::kRejected;  // a risk limit
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("10.98"));
}

TEST(Breakout, APairWithAnUnknownOutcomeIsNotDoubledWithAStop) {
    for (const auto category :
         {types::ErrorCategory::kTimeout, types::ErrorCategory::kParse}) {
        auto params = Params();
        params.resting_target = true;
        Breakout strategy(params);
        FakeContext context;
        context.venue.oco = true;
        context.venue.oco_error = category;
        Feed(strategy, context);
        strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
        EXPECT_EQ(context.venue.orders.size(), 1u);  // the pair may exist
    }
}

// An open order on kSymbol, as GetOpenOrders reports it.
types::OrderStatus OpenOrder(const char* id, Side side, types::OrderType type,
                             const char* quantity,
                             std::optional<const char*> price = std::nullopt) {
    types::OrderStatus order;
    order.order_id = id;
    order.symbol = kSymbol;
    order.side = side;
    order.type = type;
    order.quantity = D(quantity);
    order.state = types::OrderState::kNew;
    if (price && type == types::OrderType::kStop) {
        order.stop_price = D(*price);
    } else if (price) {
        order.limit_price = D(*price);
    }
    return order;
}

// FakeContext's setup arms at 13.01 with the stop at 10.98: 2.03 a unit.
BreakoutParams FractionOf(const char* symbol) {
    BreakoutParams params;
    params.symbol = symbol;
    params.quantity = D("100");
    params.risk_fraction = D("0.02");
    params.default_quote_asset = "USD";
    return params;
}

TEST(Breakout, RiskFractionPlacesNothingWhenBalancesCannotBeRead) {
    Breakout strategy(FractionOf("AAPL"));
    FakeContext context;
    context.venue.fail_balances = true;
    strategy.OnBar(context, "AAPL", Timeframe::kH1, context.bars.back());
    EXPECT_TRUE(context.venue.orders.empty());
}

TEST(Breakout, RiskFractionPlacesNothingWithoutAQuoteBalance) {
    Breakout strategy(FractionOf("AAPL"));
    FakeContext context;  // no balances at all
    strategy.OnBar(context, "AAPL", Timeframe::kH1, context.bars.back());
    EXPECT_TRUE(context.venue.orders.empty());
}

TEST(Breakout, RiskFractionSizesFromTheAvailableBalanceNotTheTotal) {
    // An equity takes default_quote_asset. 1,000 USD with 900 locked leaves
    // 100: 2 to risk, 0.9852 units.
    Breakout strategy(FractionOf("AAPL"));
    FakeContext context;
    context.venue.balances = {{"USD", D("1000"), D("100"), D("900")}};
    strategy.OnBar(context, "AAPL", Timeframe::kH1, context.bars.back());
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].quantity, D("0.9852"));
}

TEST(Breakout, RiskFractionReadsThePairsQuoteAssetUnderItsAllocation) {
    // BTC/USDT sizes from USDT, not USD, and from the 100 held rather than
    // the larger allocation of 500.
    auto params = FractionOf("BTC/USDT");
    params.allocation = D("500");
    Breakout strategy(params);
    FakeContext context;
    context.venue.balances = {{"USD", D("9000"), D("9000"), D("0")},
                              {"USDT", D("100"), D("100"), D("0")}};
    strategy.OnBar(context, "BTC/USDT", Timeframe::kH1, context.bars.back());
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].quantity, D("0.9852"));
}

// Long 1 at 13.01, its stop (stop 10.98) placed without an answer.
void LongWithAnUnansweredStop(Breakout& strategy, FakeContext& context) {
    Feed(strategy, context);  // the entry: order-1
    context.venue.reject_category = types::ErrorCategory::kTimeout;
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    context.venue.reject_category.reset();
    ASSERT_EQ(context.venue.orders.size(), 1u);
}

TEST(Breakout, AdoptsAnUnansweredStopFromOpenOrders) {
    Breakout strategy(Params());
    FakeContext context;
    LongWithAnUnansweredStop(strategy, context);
    context.venue.open_orders = {OpenOrder(
        "stop-live", Side::kSell, types::OrderType::kStop, "1", "10.98")};
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.orders.size(), 1u);  // no second stop
    EXPECT_TRUE(context.venue.cancels.empty());
    EXPECT_EQ(context.tracked_orders, std::vector<std::string>{"stop-live"});
}

TEST(Breakout, AnAdoptedStopIsPlacedAgainWhenItClosesUnfilled) {
    Breakout strategy(Params());
    FakeContext context;
    LongWithAnUnansweredStop(strategy, context);
    auto stop = OpenOrder("stop-live", Side::kSell, types::OrderType::kStop,
                          "1", "10.98");
    context.venue.open_orders = {stop};
    Feed(strategy, context, kQuietBar);
    context.venue.open_orders.clear();
    stop.state = types::OrderState::kCancelled;
    strategy.OnOrderUpdate(context, stop);
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("10.98"));
}

TEST(Breakout, PlacesTheStopAgainWhenTheUnansweredOneIsNotOpen) {
    Breakout strategy(Params());
    FakeContext context;
    LongWithAnUnansweredStop(strategy, context);
    Feed(strategy, context, kQuietBar);  // GetOpenOrders: nothing
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kStop);
}

TEST(Breakout, AnUnansweredStopIsNotLookedForWhileTheRiskGateCloses) {
    Breakout strategy(Params());
    FakeContext context;
    LongWithAnUnansweredStop(strategy, context);
    // The risk gate is closing the position: its market sell is among the
    // open orders, and is not the stop that got no answer.
    context.venue.closing_position = true;
    context.venue.open_orders = {
        OpenOrder("gate-1", Side::kSell, types::OrderType::kMarket, "1")};
    Feed(strategy, context, kQuietBar);
    EXPECT_TRUE(context.venue.cancels.empty());
    EXPECT_TRUE(context.tracked_orders.empty());
    EXPECT_EQ(context.venue.orders.size(), 1u);

    // Its close sells 0.4 and ends. The next bar finds no stop at the venue
    // and places one for the 0.6 left.
    strategy.OnFill(context, FillOf("gate-1", Side::kSell, "0.4", "12"));
    context.venue.closing_position = false;
    context.venue.open_orders.clear();
    Feed(strategy, context, kQuietBar);
    EXPECT_TRUE(context.venue.cancels.empty());
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[1].quantity, D("0.6"));
}

// A venue behind a risk gate that begins closing the position as it checks
// a market sell, and refuses it for that.
class ClosesAtTheSell : public kestrel::testing::RecordingVenue {
   public:
    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override {
        if (trip && request.type == types::OrderType::kMarket) {
            trip = false;
            closing_position = true;
            return types::MakeError(types::ErrorCategory::kRejected,
                                    "risk: position is already being closed");
        }
        return RecordingVenue::PlaceOrder(request);
    }
    bool trip = false;
};

class GatedContext : public FakeContext {
   public:
    trading::TradingVenue& Venue() override { return gated; }
    ClosesAtTheSell gated;
};

TEST(Breakout, AnExitRefusedAsTheRiskGateBeginsClosingIsStillOwed) {
    Breakout strategy(Params());
    GatedContext context;
    context.gated.cancel_result.emplace(trading::CancelOutcome::kCancelled);
    Feed(strategy, context);  // the entry: order-1
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.gated.orders.size(), 2u);  // and its stop: order-2

    // A close past the target (15.01): the exit's order is what makes the
    // gate measure its loss limit, close the position and refuse the exit.
    context.gated.trip = true;
    Feed(strategy, context, {"13", "15.5", "13", "15.2"});
    EXPECT_EQ(context.gated.orders.size(), 2u);
    EXPECT_TRUE(context.gated.closing_position);

    // The gate's close sells 0.4 and ends. The next bar closes under the
    // target, so nothing says to sell but the exit that was refused: the
    // 0.6 left is sold, not given a stop and kept.
    strategy.OnFill(context, FillOf("gate-1", Side::kSell, "0.4", "15"));
    context.gated.closing_position = false;
    Feed(strategy, context, {"15", "15", "14", "14.5"});
    ASSERT_EQ(context.gated.orders.size(), 3u);
    EXPECT_EQ(context.gated.orders[2].type, types::OrderType::kMarket);
    EXPECT_EQ(context.gated.orders[2].side, Side::kSell);
    EXPECT_EQ(context.gated.orders[2].quantity, D("0.6"));
}

// Long 1 at 13.01 with resting_target, its pair placed without an answer
// (`category`).
void LongWithAnUnansweredPair(Breakout& strategy, FakeContext& context,
                              types::ErrorCategory category) {
    context.venue.oco = true;
    context.venue.oco_error = category;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    context.venue.oco_error.reset();
    ASSERT_EQ(context.venue.orders.size(), 1u);
}

BreakoutParams WithTarget() {
    auto params = Params();
    params.resting_target = true;
    return params;
}

TEST(Breakout, AdoptsAnUnansweredPairFromOpenOrders) {
    Breakout strategy(WithTarget());
    FakeContext context;
    LongWithAnUnansweredPair(strategy, context, types::ErrorCategory::kParse);
    context.venue.open_orders = {
        OpenOrder("oco-limit", Side::kSell, types::OrderType::kLimit, "1",
                  "15.01"),
        OpenOrder("oco-stop", Side::kSell, types::OrderType::kStop, "1",
                  "10.98")};
    // A close past the target: the adopted limit is resting, so no market
    // sell for it.
    Feed(strategy, context, {"13", "15.5", "13", "15.2"});
    EXPECT_EQ(context.venue.orders.size(), 1u);
    EXPECT_TRUE(context.venue.ocos.empty());
    EXPECT_TRUE(context.venue.cancels.empty());
    EXPECT_EQ(context.tracked_orders,
              (std::vector<std::string>{"oco-limit", "oco-stop"}));
}

TEST(Breakout, AnAdoptedPairsTargetFillClosesItsStop) {
    Breakout strategy(WithTarget());
    FakeContext context;
    LongWithAnUnansweredPair(strategy, context, types::ErrorCategory::kParse);
    context.venue.open_orders = {
        OpenOrder("oco-limit", Side::kSell, types::OrderType::kLimit, "1",
                  "15.01"),
        OpenOrder("oco-stop", Side::kSell, types::OrderType::kStop, "1",
                  "10.98")};
    Feed(strategy, context, kQuietBar);
    context.venue.cancel_result = trading::CancelOutcome::kAlreadyClosed;
    strategy.OnFill(context, FillOf("oco-limit", Side::kSell, "1", "15.01"));
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"oco-stop"});
}

TEST(Breakout, CancelsALoneTargetLegAndPlacesThePairAgain) {
    Breakout strategy(WithTarget());
    FakeContext context;
    LongWithAnUnansweredPair(strategy, context, types::ErrorCategory::kNetwork);
    context.venue.open_orders = {OpenOrder(
        "half-limit", Side::kSell, types::OrderType::kLimit, "1", "15.01")};
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"half-limit"});
    EXPECT_EQ(context.venue.ocos.size(), 1u);
}

TEST(Breakout, LeavesAnUnansweredClosersOrdersAloneWhileClosed) {
    Breakout strategy(WithTarget());
    FakeContext context;
    LongWithAnUnansweredPair(strategy, context, types::ErrorCategory::kNetwork);
    context.venue.open_orders = {OpenOrder(
        "half-limit", Side::kSell, types::OrderType::kLimit, "1", "15.01")};
    context.open = false;
    Feed(strategy, context, kQuietBar);
    EXPECT_TRUE(context.venue.cancels.empty());
    EXPECT_TRUE(context.venue.ocos.empty());
}

TEST(Breakout, CancelsUnansweredLimitAndStopWithMismatchedOcoIds) {
    Breakout strategy(WithTarget());
    FakeContext context;
    LongWithAnUnansweredPair(strategy, context, types::ErrorCategory::kParse);
    auto lim =
        OpenOrder("unlinked-limit", Side::kSell, types::OrderType::kLimit, "1",
                  "15.01");
    auto stp = OpenOrder("oco-stop", Side::kSell, types::OrderType::kStop, "1",
                         "10.98");
    stp.oco_id = "7000";
    context.venue.open_orders = {lim, stp};
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.cancels,
              (std::vector<std::string>{"unlinked-limit", "oco-stop"}));
    EXPECT_EQ(context.venue.ocos.size(), 1u);
}

// Long with resting_target and breakeven_r 0.5, the pair (order-2 and
// order-3) resting; then a close raises the stop to 13.01 and the new pair
// gets no answer.
void RaisedStopUnanswered(Breakout& strategy, FakeContext& context) {
    context.venue.oco = true;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.venue.ocos.size(), 1u);
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    context.venue.oco_error = types::ErrorCategory::kTimeout;
    Feed(strategy, context, {"13.5", "14.6", "13.4", "14.5"});
    context.venue.oco_error.reset();
}

BreakoutParams WithTargetAndBreakeven() {
    auto params = WithTarget();
    params.breakeven_r = D("0.5");
    return params;
}

TEST(Breakout, ARaisedStopWithoutAnAnswerIsNotSoldAtMarket) {
    Breakout strategy(WithTargetAndBreakeven());
    FakeContext context;
    RaisedStopUnanswered(strategy, context);
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-3"});
    EXPECT_EQ(context.venue.orders.size(), 3u);  // the pair; no market sell
}

TEST(Breakout, AdoptsALoneStopLegAndMovesItToTheRaisedLevel) {
    Breakout strategy(WithTargetAndBreakeven());
    FakeContext context;
    RaisedStopUnanswered(strategy, context);
    // Only the pair's stop leg is open, at the level before the raise: it is
    // adopted, the target is left to the close, and the stop moves to 13.01.
    context.venue.open_orders = {OpenOrder(
        "lone-stop", Side::kSell, types::OrderType::kStop, "1", "10.98")};
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.cancels,
              (std::vector<std::string>{"order-3", "lone-stop"}));
    EXPECT_EQ(context.venue.ocos.size(), 1u);  // no second pair
    ASSERT_EQ(context.venue.orders.size(), 4u);
    EXPECT_EQ(context.venue.orders[3].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[3].stop_price, D("13.01"));
}

BreakoutParams FlattenAtClose() {
    auto params = Params();
    params.flatten_at_close = true;
    params.target_multiple = D("0");
    return params;
}

// Long 0.99895 after a 0.00105 base-asset fee (0.9989 to the lot), its stop
// unanswered; then the closing flatten finds GetOpenOrders failing.
void FlattenWithOpenOrdersUnreadable(Breakout& strategy, FakeContext& context) {
    Feed(strategy, context);
    auto buy = FillOf("order-1", Side::kBuy, "1", "13.01");
    buy.fee = D("0.00105");
    buy.fee_asset = "BTC";
    context.venue.reject_category = types::ErrorCategory::kTimeout;
    strategy.OnFill(context, buy);
    context.venue.reject_category.reset();
    context.venue.fail_open_orders = true;
    strategy.OnSessionClosing(context, Hour(6));
    context.venue.fail_open_orders = false;
}

TEST(Breakout, AFlattenWaitsWhileOpenOrdersCannotBeRead) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    std::vector<std::string> errors;
    context.log = LogContext(
        "breakout", [&](LogContext::Level level, std::string_view line) {
            if (level == LogContext::Level::kError) {
                errors.emplace_back(line);
            }
        });
    FlattenWithOpenOrdersUnreadable(strategy, context);
    EXPECT_EQ(context.venue.orders.size(), 1u);  // no sell beside the stop
    EXPECT_TRUE(std::ranges::any_of(errors, [](const std::string& line) {
        return line.find("cannot read open orders") != std::string::npos;
    }));
}

TEST(Breakout, ADeferredFlattenSellsAtTheOpenAfterAdoptingTheStop) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    FlattenWithOpenOrdersUnreadable(strategy, context);
    // The stop that got no answer is open, at the fee-netted lot: adopted,
    // then cancelled so the flatten sells it.
    context.venue.open_orders = {OpenOrder(
        "stop-live", Side::kSell, types::OrderType::kStop, "0.9989", "10.98")};
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    strategy.OnSessionOpen(context);
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"stop-live"});
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[1].quantity, D("0.9989"));
}

TEST(Breakout, ALateEntryFillWaitsForTheOldSizedStopToSettle) {
    Breakout strategy(Params());
    FakeContext context;
    Feed(strategy, context);
    // 0.4 of the entry fills; the next bar disarms the rest, and the stop
    // for 0.4 gets no answer.
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "0.4", "13.01"));
    context.venue.cancel_result = trading::CancelOutcome::kAlreadyClosed;
    context.venue.reject_category = types::ErrorCategory::kTimeout;
    Feed(strategy, context, kQuietBar);
    context.venue.reject_category.reset();
    context.venue.open_orders = {OpenOrder(
        "stop-04", Side::kSell, types::OrderType::kStop, "0.4", "10.98")};

    // The rest of the entry (0.6) fills late. The 0.4 stop cannot serve 1,
    // and cancelling it fails: no new stop yet.
    context.venue.cancel_error = types::ErrorCategory::kNetwork;
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "0.6", "13.01"));
    EXPECT_EQ(context.venue.orders.size(), 1u);

    // Next bar, the 0.4 stop has filled: still no new stop until its fill
    // arrives.
    context.venue.cancel_error.reset();
    context.venue.cancel_result = trading::CancelOutcome::kAlreadyFilled;
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.orders.size(), 1u);

    // Its fill leaves 0.6, which the next bar protects.
    strategy.OnFill(context, FillOf("stop-04", Side::kSell, "0.4", "10.98"));
    context.venue.open_orders.clear();
    Feed(strategy, context, kQuietBar);
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[1].quantity, D("0.6"));
}

// A short's setup: the entry sells at 11.99, its stop buys at 14.02.
void ShortSetup(FakeContext& context) {
    context.bars.clear();
    for (const auto& b :
         std::vector<std::array<const char*, 4>>{{"13", "15", "11", "13"},
                                                 {"13", "15", "12", "13"},
                                                 {"13", "15", "10", "13"},
                                                 {"13", "15", "11", "13"},
                                                 {"13", "14", "12", "13"}}) {
        context.Add(b);
    }
}

BreakoutParams AsShort(BreakoutParams params) {
    params.direction = BreakoutParams::Direction::kShort;
    return params;
}

TEST(Breakout, AShortAdoptsAnUnansweredBuyStopAndIgnoresSells) {
    Breakout strategy(AsShort(Params()));
    FakeContext context;
    ShortSetup(context);
    Feed(strategy, context);
    context.venue.reject_category = types::ErrorCategory::kTimeout;
    strategy.OnFill(context, FillOf("order-1", Side::kSell, "1", "11.99"));
    context.venue.reject_category.reset();
    context.venue.open_orders = {
        OpenOrder("other-sell", Side::kSell, types::OrderType::kLimit, "1",
                  "20"),
        OpenOrder("short-stop", Side::kBuy, types::OrderType::kStop, "1",
                  "14.02")};
    Feed(strategy, context, {"12.5", "13", "12", "12.5"});
    EXPECT_EQ(context.tracked_orders, std::vector<std::string>{"short-stop"});
    EXPECT_EQ(context.venue.orders.size(), 1u);
    EXPECT_TRUE(context.venue.cancels.empty());
}

TEST(Breakout, AShortAdoptsAnUnansweredPair) {
    auto params = AsShort(WithTarget());
    Breakout strategy(params);
    FakeContext context;
    ShortSetup(context);
    context.venue.oco = true;
    context.venue.oco_error = types::ErrorCategory::kTimeout;
    Feed(strategy, context);  // short entry stop at 11.99, stop 14.02
    strategy.OnFill(context, FillOf("order-1", Side::kSell, "1", "11.99"));
    context.venue.oco_error.reset();
    ASSERT_EQ(context.venue.orders.size(), 1u);
    // The pair's legs buy: the target below, the stop above.
    context.venue.open_orders = {
        OpenOrder("oco-limit", Side::kBuy, types::OrderType::kLimit, "1",
                  "9.99"),
        OpenOrder("oco-stop", Side::kBuy, types::OrderType::kStop, "1",
                  "14.02")};
    Feed(strategy, context, {"12.5", "13", "12", "12.5"});
    EXPECT_EQ(context.tracked_orders,
              (std::vector<std::string>{"oco-limit", "oco-stop"}));
    EXPECT_EQ(context.venue.orders.size(), 1u);
    EXPECT_TRUE(context.venue.ocos.empty());
    EXPECT_TRUE(context.venue.cancels.empty());
}

TEST(Breakout, AStopWaitsWhileOpenOrdersCannotBeRead) {
    Breakout strategy(Params());
    FakeContext context;
    std::vector<std::string> errors;
    context.log = LogContext(
        "breakout", [&](LogContext::Level level, std::string_view line) {
            if (level == LogContext::Level::kError) {
                errors.emplace_back(line);
            }
        });
    LongWithAnUnansweredStop(strategy, context);
    // The unanswered stop may rest: nothing is placed beside it while the
    // open orders cannot be read, bar after bar, even below the stop.
    context.venue.fail_open_orders = true;
    Feed(strategy, context, kQuietBar);
    Feed(strategy, context, {"12", "12", "10.5", "10.6"});
    EXPECT_EQ(context.venue.orders.size(), 1u);
    const auto attempts =
        std::ranges::count_if(errors, [](const std::string& line) {
            return line.find("cannot read open orders") != std::string::npos;
        });
    EXPECT_EQ(attempts, 2);
    // Readable again and nothing resting: closed below the stop, so a stop
    // would be refused or sell at once. It sells at market.
    context.venue.fail_open_orders = false;
    Feed(strategy, context, {"10.6", "10.7", "10.4", "10.5"});
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
}

// Sell orders placed from the `first`th on.
std::ptrdiff_t SellsFrom(const FakeContext& context, std::size_t first) {
    return std::count_if(
        context.venue.orders.begin() + static_cast<std::ptrdiff_t>(first),
        context.venue.orders.end(), [](const types::OrderRequest& order) {
            return order.side == Side::kSell;
        });
}

// The venue's BTC balance: what StillHeld reads on a spot venue.
void HoldsBtc(FakeContext& context, const char* quantity) {
    context.venue.balances = {{"BTC", D(quantity), D(quantity), D("0")}};
}

// Long 1 with its stop (order-2) resting; the closing flatten cancels the
// stop and its market sell gets no answer.
void FlattenUnanswered(Breakout& strategy, FakeContext& context,
                       Side entry_side = Side::kBuy,
                       const char* entry_price = "13.01") {
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", entry_side, "1", entry_price));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    context.venue.reject_type = types::OrderType::kMarket;
    context.venue.reject_type_category = types::ErrorCategory::kTimeout;
    strategy.OnSessionClosing(context, Hour(6));
    context.venue.reject_type.reset();
    context.venue.reject_type_category.reset();
}

TEST(Breakout, AnUnansweredExitProtectsTheLongAgainAtOnce) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    HoldsBtc(context, "1");  // the sale did not go through
    FlattenUnanswered(strategy, context);
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-2"});
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[2].quantity, D("1"));
    // The next bar tries the exit again: the new stop cancelled, then sold.
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.cancels,
              (std::vector<std::string>{"order-2", "order-3"}));
    ASSERT_EQ(context.venue.orders.size(), 4u);
    EXPECT_EQ(context.venue.orders[3].type, types::OrderType::kMarket);
}

TEST(Breakout, AnUnansweredExitThatWentThroughGetsNoStop) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    HoldsBtc(context, "0");  // sold: a stop now would sell short on margin
    FlattenUnanswered(strategy, context);
    EXPECT_EQ(context.venue.orders.size(), 2u);
    // Its fill, from an order the strategy never learned of, makes it flat,
    // so the next bar sells nothing (it may arm a new entry).
    strategy.OnFill(context, FillOf("exit-unseen", Side::kSell, "1", "12"));
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(SellsFrom(context, 2), 0);
}

TEST(Breakout, AnUnansweredExitGetsNoStopWhenTheHoldingIsUnknown) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    context.venue.fail_balances = true;
    FlattenUnanswered(strategy, context);
    EXPECT_EQ(context.venue.orders.size(), 2u);
    // Unknown on the retry too: sent again rather than leaving the long open.
    Feed(strategy, context, kQuietBar);
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kMarket);
}

TEST(Breakout, AnUnansweredExitPastTheStopGetsNoStop) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    HoldsBtc(context, "1");
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    // The last close is under the stop (10.98): a stop there would be refused
    // or sell at once, so the exit is only tried again.
    context.Add({"11", "11", "10.5", "10.6"});
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    context.venue.reject_type = types::OrderType::kMarket;
    context.venue.reject_type_category = types::ErrorCategory::kTimeout;
    strategy.OnSessionClosing(context, Hour(6));
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-2"});
    EXPECT_EQ(context.venue.orders.size(), 2u);
}

TEST(Breakout, AnUnansweredExitStillWorkingIsAdopted) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    HoldsBtc(context, "1");
    context.venue.open_orders = {
        OpenOrder("exit-live", Side::kSell, types::OrderType::kMarket, "1")};
    FlattenUnanswered(strategy, context);
    EXPECT_EQ(context.venue.orders.size(), 2u);  // no stop beside it
    EXPECT_EQ(context.tracked_orders, std::vector<std::string>{"exit-live"});
    // Its fill makes us flat: the next bar sells nothing (it may arm a new
    // entry).
    context.venue.open_orders.clear();
    strategy.OnFill(context, FillOf("exit-live", Side::kSell, "1", "12"));
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(SellsFrom(context, 2), 0);
}

TEST(Breakout, AnUnansweredExitShowingUpLateTakesDownTheStopPutBack) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    HoldsBtc(context, "1");
    FlattenUnanswered(strategy, context);
    ASSERT_EQ(context.venue.orders.size(), 3u);  // the stop put back
    // The next bar finds the sale working after all: adopted as the exit, the
    // stop put back is cancelled, and no second sale is sent.
    context.venue.open_orders = {
        OpenOrder("exit-late", Side::kSell, types::OrderType::kMarket, "1")};
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.tracked_orders, std::vector<std::string>{"exit-late"});
    EXPECT_EQ(context.venue.cancels,
              (std::vector<std::string>{"order-2", "order-3"}));
    EXPECT_EQ(context.venue.orders.size(), 3u);
}

TEST(Breakout, AnUnansweredExitPutsBackAPlainStopNotAPair) {
    auto params = FlattenAtClose();
    params.resting_target = true;
    params.target_multiple = D("1");
    Breakout strategy(params);
    FakeContext context;
    context.venue.oco = true;
    HoldsBtc(context, "1");
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.venue.ocos.size(), 1u);  // target order-2, stop order-3
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    context.venue.reject_type = types::OrderType::kMarket;
    context.venue.reject_type_category = types::ErrorCategory::kTimeout;
    strategy.OnSessionClosing(context, Hour(6));
    // With the exit due, a target would only be cancelled again.
    EXPECT_EQ(context.venue.ocos.size(), 1u);
    ASSERT_EQ(context.venue.orders.size(), 4u);
    EXPECT_EQ(context.venue.orders[3].type, types::OrderType::kStop);
}

TEST(Breakout, AnUnansweredExitReadsTheVenuesPositionFirst) {
    // A venue that lists positions (Schwab, the paper venue) is asked for the
    // symbol's: here it shows only part of the long, so the sale went
    // through at least in part, and no stop goes back, whatever the balances.
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    HoldsBtc(context, "1");
    types::Position position;
    position.symbol = kSymbol;
    position.quantity = D("0.4");
    context.venue.positions = {position};
    FlattenUnanswered(strategy, context);
    EXPECT_EQ(context.venue.orders.size(), 2u);
}

TEST(Breakout, AnUnansweredExitPutsTheStopBackForAListedPosition) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    types::Position position;
    position.symbol = kSymbol;
    position.quantity = D("1");
    context.venue.positions = {position};  // no balances listed
    FlattenUnanswered(strategy, context);
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kStop);
}

TEST(Breakout, AStopPutBackWithoutAnAnswerIsAdoptedNotCancelled) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    HoldsBtc(context, "1");
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    // Both the exit and the stop put back get no answer.
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    context.venue.reject_category = types::ErrorCategory::kTimeout;
    strategy.OnSessionClosing(context, Hour(6));
    context.venue.reject_category.reset();
    EXPECT_EQ(context.venue.orders.size(), 2u);
    // The stop turns up: adopted (not cancelled as a stray), then cancelled
    // by the exit's retry, which sells.
    context.venue.open_orders = {OpenOrder(
        "stop-late", Side::kSell, types::OrderType::kStop, "1", "10.98")};
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.tracked_orders, std::vector<std::string>{"stop-late"});
    EXPECT_EQ(context.venue.cancels,
              (std::vector<std::string>{"order-2", "stop-late"}));
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kMarket);
}

TEST(Breakout, AnUnansweredExitWaitsWhenOpenOrdersCannotBeRead) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    HoldsBtc(context, "1");
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    context.venue.reject_type = types::OrderType::kMarket;
    context.venue.reject_type_category = types::ErrorCategory::kTimeout;
    context.venue.fail_open_orders = true;
    strategy.OnSessionClosing(context, Hour(6));
    context.venue.reject_type.reset();
    context.venue.reject_type_category.reset();
    context.venue.fail_open_orders = false;
    EXPECT_EQ(context.venue.orders.size(), 2u);  // nothing placed blind
    // Readable on the next bar: the late exit is still looked for.
    context.venue.open_orders = {
        OpenOrder("exit-late", Side::kSell, types::OrderType::kMarket, "1")};
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.tracked_orders, std::vector<std::string>{"exit-late"});
    EXPECT_EQ(context.venue.orders.size(), 2u);
}

TEST(Breakout, AShortsUnansweredCoverWaitsForTheNextBar) {
    Breakout strategy(AsShort(FlattenAtClose()));
    FakeContext context;
    ShortSetup(context);
    FlattenUnanswered(strategy, context, Side::kSell, "11.99");
    // No buy-stop beside a cover that may have gone through.
    EXPECT_EQ(context.venue.orders.size(), 2u);
}

TEST(Breakout, AnUnansweredSpotExitAlreadySoldIsNotSentAgain) {
    std::vector<std::string> errors;
    std::vector<std::string> infos;
    const LogContext log("breakout",
                         [&](LogContext::Level level, std::string_view line) {
                             if (level == LogContext::Level::kError) {
                                 errors.emplace_back(line);
                             } else if (level == LogContext::Level::kInfo) {
                                 infos.emplace_back(line);
                             }
                         });

    // At the timeout BTC is still held, so a plain stop (order-3) goes back;
    // then the unanswered sale fills on the venue (spot balances omit zero
    // BTC and list only USD) while GetFills has not delivered its fill yet.
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    context.log = log;
    HoldsBtc(context, "1");
    FlattenUnanswered(strategy, context);
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kStop);

    context.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};
    Feed(strategy, context, kQuietBar);
    // The stop put back is cancelled, no second market sell is sent, and
    // BusyWithOrders stays true until the delayed fill arrives.
    EXPECT_EQ(context.venue.cancels,
              (std::vector<std::string>{"order-2", "order-3"}));
    EXPECT_EQ(SellsFrom(context, 3), 0);
    EXPECT_TRUE(strategy.BusyWithOrders());

    // Subsequent bars and closing hooks (even if balances fail meanwhile)
    // neither resend nor log an error.
    context.venue.fail_balances = true;
    Feed(strategy, context, kQuietBar);
    strategy.OnSessionClosing(context, Hour(30));
    EXPECT_EQ(SellsFrom(context, 3), 0);
    EXPECT_TRUE(errors.empty());

    // When the delayed fill arrives, it closes the trade cleanly without
    // "unexpected sell ... while flat", and the next setup can arm.
    context.venue.fail_balances = false;
    strategy.OnFill(context, FillOf("exit-unseen", Side::kSell, "1", "12"));
    EXPECT_TRUE(errors.empty());
    EXPECT_FALSE(strategy.BusyWithOrders());
    ASSERT_TRUE(strategy.HeldPositions().has_value());
    EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
    ASSERT_FALSE(infos.empty());
    EXPECT_EQ(infos.back(),
              "breakout symbol=BTC/USD: long closed by order exit-unseen at "
              "12; entered at 13.01");

    // In the new session, the next setup can arm.
    strategy.OnSessionOpen(context);
    Feed(strategy, context, {"12", "14", "10", "12"});
    Feed(strategy, context, {"12", "13", "10", "12"});
    Feed(strategy, context, {"12", "15", "10", "12"});
    Feed(strategy, context, {"12", "13", "11", "12"});
    ASSERT_EQ(context.venue.orders.size(), 4u);
    EXPECT_EQ(context.venue.orders[3].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[3].type, types::OrderType::kStop);
}

TEST(Breakout, AnUnansweredExitWhoseFillNeverArrivesGoesByTheHolding) {
    // Where the exit's fill is never delivered (on Schwab the runner cannot
    // tell an unanswered order's fill is this run's), waiting for it would
    // keep the strategy busy for good: after two bars it goes by the venue.
    for (const bool still_held : {false, true}) {
        SCOPED_TRACE(still_held ? "still held" : "sold");
        std::vector<std::string> errors;
        const LogContext log(
            "breakout", [&](LogContext::Level level, std::string_view line) {
                if (level == LogContext::Level::kError) {
                    errors.emplace_back(line);
                }
            });
        Breakout strategy(FlattenAtClose());
        FakeContext context;
        context.log = log;
        HoldsBtc(context, "1");
        FlattenUnanswered(strategy, context);
        ASSERT_EQ(context.venue.orders.size(), 3u);

        // The venue shows the sale: kExiting, waiting for its fill.
        context.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};
        Feed(strategy, context, kQuietBar);
        EXPECT_TRUE(strategy.BusyWithOrders());
        Feed(strategy, context, kQuietBar);  // one bar: still waiting
        EXPECT_TRUE(strategy.BusyWithOrders());
        EXPECT_TRUE(errors.empty());
        EXPECT_EQ(SellsFrom(context, 3), 0);

        if (still_held) {
            // A read that showed it sold was wrong: the coins are back.
            HoldsBtc(context, "1");
        }
        Feed(strategy, context, kQuietBar);  // two bars: decides
        ASSERT_EQ(errors.size(), 1u);
        if (still_held) {
            EXPECT_NE(errors[0].find("still shows the position"),
                      std::string::npos);
            EXPECT_EQ(SellsFrom(context, 3), 1);  // exits again
        } else {
            EXPECT_NE(errors[0].find("treating it as sold"),
                      std::string::npos);
            EXPECT_FALSE(strategy.BusyWithOrders());
            EXPECT_EQ(SellsFrom(context, 3), 0);
            ASSERT_TRUE(strategy.HeldPositions().has_value());
            EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
        }
    }
}

TEST(Breakout, AnUnansweredSpotExitCountsBaseFeeDustAsSold) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    Feed(strategy, context);
    auto buy = FillOf("order-1", Side::kBuy, "1", "13.01");
    buy.fee = D("0.00105");
    buy.fee_asset = "BTC";
    strategy.OnFill(context, buy);  // 0.99895 held, 0.9989 sellable
    ASSERT_EQ(context.venue.orders.size(), 2u);

    // The 0.9989 market exit sold, leaving 0.00005 sub-lot dust on the venue.
    HoldsBtc(context, "0.00005");
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    context.venue.reject_type = types::OrderType::kMarket;
    context.venue.reject_type_category = types::ErrorCategory::kTimeout;
    strategy.OnSessionClosing(context, Hour(6));
    context.venue.reject_type.reset();
    context.venue.reject_type_category.reset();

    EXPECT_EQ(context.venue.orders.size(), 2u);  // no stop
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.orders.size(), 2u);  // no second sell
    strategy.OnFill(context,
                    FillOf("exit-unseen", Side::kSell, "0.9989", "12"));
    EXPECT_FALSE(strategy.BusyWithOrders());
}

// A FakeContext with optional GetPositions failure independent of
// GetOpenOrders.
class SymbolContext : public FakeContext {
   public:
    SymbolContext() {
        custom_venue.balances = {{"USD", D("10000"), D("10000"), D("0")}};
    }
    trading::TradingVenue& Venue() override { return custom_venue; }
    types::Result<types::SymbolInfo> SymbolInfo(
        const types::Symbol& sym) override {
        return types::SymbolInfo{sym, D("0.01"), D("0.0001"), D("0.0001"), {}};
    }

    struct CustomVenue : kestrel::testing::RecordingVenue {
        bool fail_positions_only = false;
        types::Result<std::vector<types::Position>> GetPositions() override {
            if (fail_positions_only) {
                return types::MakeError(types::ErrorCategory::kNetwork, "down");
            }
            return RecordingVenue::GetPositions();
        }
    };

    CustomVenue custom_venue;
};

types::Fill SymbolFill(const std::string& symbol, const char* order_id,
                       Side side, const char* quantity, const char* price) {
    auto fill = FillOf(order_id, side, quantity, price);
    fill.symbol = symbol;
    return fill;
}

types::Position PositionOf(const std::string& symbol, const char* quantity) {
    types::Position position;
    position.symbol = symbol;
    position.quantity = D(quantity);
    return position;
}

TEST(Breakout, AnUnansweredEquityExitChecksPositionsWithoutReadingBalances) {
    auto params = FlattenAtClose();
    params.symbol = "SPY";

    // Sold flat: Schwab and Paper omit flat equity positions, and balances
    // hold only USD (failing balances here proves GetBalances is not called).
    {
        std::vector<std::string> errors;
        Breakout strategy(params);
        SymbolContext context;
        context.log = LogContext(
            "breakout", [&](LogContext::Level level, std::string_view line) {
                if (level == LogContext::Level::kError) {
                    errors.emplace_back(line);
                }
            });
        context.custom_venue.fail_balances = true;
        strategy.OnBar(context, "SPY", Timeframe::kH1, context.bars.back());
        strategy.OnFill(context,
                        SymbolFill("SPY", "order-1", Side::kBuy, "1", "13.01"));
        ASSERT_EQ(context.custom_venue.orders.size(), 2u);

        context.custom_venue.cancel_result = trading::CancelOutcome::kCancelled;
        context.custom_venue.reject_type = types::OrderType::kMarket;
        context.custom_venue.reject_type_category =
            types::ErrorCategory::kTimeout;
        strategy.OnSessionClosing(context, Hour(6));
        context.custom_venue.reject_type.reset();
        context.custom_venue.reject_type_category.reset();

        EXPECT_EQ(context.custom_venue.get_balances_calls, 0);
        EXPECT_EQ(context.custom_venue.orders.size(), 2u);
        strategy.OnBar(context, "SPY", Timeframe::kH1, context.Add(kQuietBar));
        strategy.OnSessionOpen(context);
        strategy.OnSessionClosing(context, Hour(30));
        EXPECT_EQ(context.custom_venue.get_balances_calls, 0);
        EXPECT_EQ(context.custom_venue.orders.size(), 2u);  // no second sell
        EXPECT_TRUE(errors.empty());

        strategy.OnFill(
            context, SymbolFill("SPY", "exit-unseen", Side::kSell, "1", "12"));
        EXPECT_TRUE(errors.empty());
        EXPECT_FALSE(strategy.BusyWithOrders());
    }

    // Still held in GetPositions: puts the stop back and resends on the retry.
    {
        Breakout strategy(params);
        SymbolContext context;
        context.custom_venue.positions = {PositionOf("SPY", "1")};
        strategy.OnBar(context, "SPY", Timeframe::kH1, context.bars.back());
        strategy.OnFill(context,
                        SymbolFill("SPY", "order-1", Side::kBuy, "1", "13.01"));
        context.custom_venue.cancel_result = trading::CancelOutcome::kCancelled;
        context.custom_venue.reject_type = types::OrderType::kMarket;
        context.custom_venue.reject_type_category =
            types::ErrorCategory::kTimeout;
        strategy.OnSessionClosing(context, Hour(6));
        context.custom_venue.reject_type.reset();
        context.custom_venue.reject_type_category.reset();

        ASSERT_EQ(context.custom_venue.orders.size(), 3u);
        EXPECT_EQ(context.custom_venue.orders[2].type, types::OrderType::kStop);
        strategy.OnBar(context, "SPY", Timeframe::kH1, context.Add(kQuietBar));
        ASSERT_EQ(context.custom_venue.orders.size(), 4u);
        EXPECT_EQ(context.custom_venue.orders[3].type,
                  types::OrderType::kMarket);
    }

    // Unknown (GetPositions fails while GetOpenOrders answers): no stop at
    // once, and resends on the next bar.
    {
        Breakout strategy(params);
        SymbolContext context;
        context.custom_venue.fail_positions_only = true;
        strategy.OnBar(context, "SPY", Timeframe::kH1, context.bars.back());
        strategy.OnFill(context,
                        SymbolFill("SPY", "order-1", Side::kBuy, "1", "13.01"));
        context.custom_venue.cancel_result = trading::CancelOutcome::kCancelled;
        context.custom_venue.reject_type = types::OrderType::kMarket;
        context.custom_venue.reject_type_category =
            types::ErrorCategory::kTimeout;
        strategy.OnSessionClosing(context, Hour(6));
        context.custom_venue.reject_type.reset();
        context.custom_venue.reject_type_category.reset();

        EXPECT_EQ(context.custom_venue.orders.size(), 2u);
        strategy.OnBar(context, "SPY", Timeframe::kH1, context.Add(kQuietBar));
        ASSERT_EQ(context.custom_venue.orders.size(), 3u);
        EXPECT_EQ(context.custom_venue.orders[2].type,
                  types::OrderType::kMarket);
    }
}

TEST(Breakout, AShortsUnansweredCoverChecksNegativePositionBeforeResending) {
    // Still short (-1 in GetPositions): resends the market buy-to-cover on
    // the next bar.
    {
        Breakout strategy(AsShort(FlattenAtClose()));
        FakeContext context;
        ShortSetup(context);
        context.venue.positions = {PositionOf(kSymbol, "-1")};
        FlattenUnanswered(strategy, context, Side::kSell, "11.99");
        EXPECT_EQ(context.venue.orders.size(), 2u);
        Feed(strategy, context, {"12.5", "13", "12", "12.5"});
        ASSERT_EQ(context.venue.orders.size(), 3u);
        EXPECT_EQ(context.venue.orders[2].side, Side::kBuy);
        EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kMarket);
        EXPECT_EQ(context.venue.orders[2].quantity, D("1"));
    }

    // Already covered flat (omitted from GetPositions, even with a positive
    // BTC balance listed): does not send a second market buy, and absorbs the
    // delayed cover fill cleanly without "unexpected buy ... while flat".
    {
        std::vector<std::string> errors;
        std::vector<std::string> infos;
        Breakout strategy(AsShort(FlattenAtClose()));
        FakeContext context;
        context.log = LogContext(
            "breakout", [&](LogContext::Level level, std::string_view line) {
                if (level == LogContext::Level::kError) {
                    errors.emplace_back(line);
                } else if (level == LogContext::Level::kInfo) {
                    infos.emplace_back(line);
                }
            });
        ShortSetup(context);
        HoldsBtc(context, "5");  // ignored for shorts
        FlattenUnanswered(strategy, context, Side::kSell, "11.99");
        EXPECT_EQ(context.venue.orders.size(), 2u);
        errors.clear();  // clear the expected bare-short error from Exit()

        Feed(strategy, context, {"12.5", "13", "12", "12.5"});
        strategy.OnSessionClosing(context, Hour(30));
        EXPECT_EQ(context.venue.orders.size(), 2u);  // no second buy
        EXPECT_EQ(context.venue.get_balances_calls, 0);
        EXPECT_TRUE(errors.empty());
        EXPECT_TRUE(strategy.BusyWithOrders());

        strategy.OnFill(context,
                        FillOf("cover-unseen", Side::kBuy, "1", "11"));
        EXPECT_TRUE(errors.empty());
        EXPECT_FALSE(strategy.BusyWithOrders());
        ASSERT_TRUE(strategy.HeldPositions().has_value());
        EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
        ASSERT_FALSE(infos.empty());
        EXPECT_EQ(infos.back(),
                  "breakout symbol=BTC/USD: short closed by order cover-unseen "
                  "at 11; entered at 11.99");
    }

    // Unknown (GetPositions fails while GetOpenOrders answers): resends the
    // market cover on the next bar.
    {
        Breakout strategy(AsShort(FlattenAtClose()));
        SymbolContext context;
        ShortSetup(context);
        context.custom_venue.fail_positions_only = true;
        strategy.OnBar(context, kSymbol, Timeframe::kH1, context.bars.back());
        strategy.OnFill(context, FillOf("order-1", Side::kSell, "1", "11.99"));
        context.custom_venue.cancel_result = trading::CancelOutcome::kCancelled;
        context.custom_venue.reject_type = types::OrderType::kMarket;
        context.custom_venue.reject_type_category =
            types::ErrorCategory::kTimeout;
        strategy.OnSessionClosing(context, Hour(6));
        context.custom_venue.reject_type.reset();
        context.custom_venue.reject_type_category.reset();

        EXPECT_EQ(context.custom_venue.orders.size(), 2u);
        strategy.OnBar(context, kSymbol, Timeframe::kH1,
                       context.Add({"12.5", "13", "12", "12.5"}));
        ASSERT_EQ(context.custom_venue.orders.size(), 3u);
        EXPECT_EQ(context.custom_venue.orders[2].side, Side::kBuy);
        EXPECT_EQ(context.custom_venue.orders[2].type,
                  types::OrderType::kMarket);
    }

    // Reversed long -> short (direction == kLong, mShort == true): kSold keeps
    // mShort true until the delayed buy-to-cover fill arrives.
    {
        std::vector<std::string> errors;
        auto params = FlattenAtClose();
        params.reverse = true;
        Breakout strategy(params);
        FakeContext context;
        context.log = LogContext(
            "breakout", [&](LogContext::Level level, std::string_view line) {
                if (level == LogContext::Level::kError) {
                    errors.emplace_back(line);
                }
            });
        Feed(strategy, context);
        strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
        // Stopped out (order-2) -> market short entry (order-3) -> short stop
        // (order-4).
        strategy.OnFill(context, FillOf("order-2", Side::kSell, "1", "10.98"));
        strategy.OnFill(context, FillOf("order-3", Side::kSell, "1", "10.98"));
        ASSERT_EQ(context.venue.orders.size(), 4u);

        context.venue.cancel_result = trading::CancelOutcome::kCancelled;
        context.venue.reject_type = types::OrderType::kMarket;
        context.venue.reject_type_category = types::ErrorCategory::kTimeout;
        strategy.OnSessionClosing(context, Hour(6));
        context.venue.reject_type.reset();
        context.venue.reject_type_category.reset();
        errors.clear();

        Feed(strategy, context, {"10.5", "11", "10", "10.5"});
        EXPECT_EQ(context.venue.orders.size(), 4u);  // no second cover
        strategy.OnFill(context,
                        FillOf("cover-unseen", Side::kBuy, "1", "10.5"));
        EXPECT_TRUE(errors.empty());
        EXPECT_FALSE(strategy.BusyWithOrders());
    }
}

TEST(Breakout, APartlyFilledUnansweredExitSellsTheRemainderOnceItsFillArrives) {
    Breakout strategy(FlattenAtClose());
    FakeContext context;
    context.venue.positions = {PositionOf(kSymbol, "0.4")};
    FlattenUnanswered(strategy, context);
    EXPECT_EQ(context.venue.orders.size(), 2u);

    // Before the 0.6 fill arrives, 0.4 < 1 is not resent as a 1.0 sell.
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.orders.size(), 2u);

    // Once the 0.6 fill reduces mHeld to 0.4, a transient read error
    // (kUnknown) waits in kExiting rather than sending a duplicate sell; when
    // the read recovers showing 0.4 held, the remaining 0.4 is sold.
    strategy.OnFill(context, FillOf("exit-part", Side::kSell, "0.6", "12"));
    context.venue.positions.clear();
    context.venue.fail_balances = true;
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.orders.size(), 2u);

    context.venue.fail_balances = false;
    context.venue.positions = {PositionOf(kSymbol, "0.4")};
    Feed(strategy, context, kQuietBar);
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[2].quantity, D("0.4"));
    strategy.OnFill(context, FillOf("order-3", Side::kSell, "0.4", "12"));
    EXPECT_FALSE(strategy.BusyWithOrders());

    // Full 2-leg fill (0.6 + 0.4 = 1.0, venue already flat 0) with a read
    // error between the two legs: sends no duplicate 0.4 sell and absorbs the
    // second leg cleanly.
    std::vector<std::string> errors;
    Breakout two_legs(FlattenAtClose());
    FakeContext two_ctx;
    two_ctx.log = LogContext(
        "breakout", [&](LogContext::Level level, std::string_view line) {
            if (level == LogContext::Level::kError) {
                errors.emplace_back(line);
            }
        });
    HoldsBtc(two_ctx, "0");
    FlattenUnanswered(two_legs, two_ctx);
    Feed(two_legs, two_ctx, kQuietBar);
    two_legs.OnFill(two_ctx, FillOf("exit-two", Side::kSell, "0.6", "12"));
    two_ctx.venue.fail_balances = true;
    Feed(two_legs, two_ctx, kQuietBar);
    EXPECT_EQ(two_ctx.venue.orders.size(), 2u);  // no duplicate 0.4 sell
    two_ctx.venue.fail_balances = false;
    Feed(two_legs, two_ctx, kQuietBar);
    EXPECT_EQ(two_ctx.venue.orders.size(), 2u);  // now sees 0 -> stays exiting
    two_legs.OnFill(two_ctx, FillOf("exit-two", Side::kSell, "0.4", "12"));
    EXPECT_TRUE(errors.empty());
    EXPECT_FALSE(two_legs.BusyWithOrders());
}

TEST(Breakout, ADoubleTimeoutOnExitAndStopStillChecksTheHolding) {
    // Both the exit and the stop put back get no answer, and the exit
    // actually filled on the venue meanwhile.
    // (a) GetOpenOrders is empty: no duplicate exit is sent.
    {
        std::vector<std::string> errors;
        Breakout strategy(FlattenAtClose());
        FakeContext context;
        context.log = LogContext(
            "breakout", [&](LogContext::Level level, std::string_view line) {
                if (level == LogContext::Level::kError) {
                    errors.emplace_back(line);
                }
            });
        HoldsBtc(context, "1");
        Feed(strategy, context);
        strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
        context.venue.cancel_result = trading::CancelOutcome::kCancelled;
        context.venue.reject_category = types::ErrorCategory::kTimeout;
        strategy.OnSessionClosing(context, Hour(6));
        context.venue.reject_category.reset();
        errors.clear();

        HoldsBtc(context, "0");  // the exit filled
        Feed(strategy, context, kQuietBar);
        EXPECT_EQ(context.venue.orders.size(), 2u);  // no duplicate exit
        strategy.OnFill(context, FillOf("exit-unseen", Side::kSell, "1", "12"));
        EXPECT_TRUE(errors.empty());
        EXPECT_FALSE(strategy.BusyWithOrders());
    }

    // (b) Margin/equity account where stop-late rested alongside the filled
    // exit: stop-late is cancelled (not adopted) and no second exit is sent.
    {
        auto params = FlattenAtClose();
        params.symbol = "SPY";
        Breakout strategy(params);
        SymbolContext context;
        context.custom_venue.positions = {PositionOf("SPY", "1")};
        strategy.OnBar(context, "SPY", Timeframe::kH1, context.bars.back());
        strategy.OnFill(context,
                        SymbolFill("SPY", "order-1", Side::kBuy, "1", "13.01"));
        context.custom_venue.cancel_result = trading::CancelOutcome::kCancelled;
        context.custom_venue.reject_category = types::ErrorCategory::kTimeout;
        strategy.OnSessionClosing(context, Hour(6));
        context.custom_venue.reject_category.reset();

        context.custom_venue.positions.clear();  // sold flat
        types::OrderStatus stop_late = OpenOrder(
            "stop-late", Side::kSell, types::OrderType::kStop, "1", "10.98");
        stop_late.symbol = "SPY";
        context.custom_venue.open_orders = {stop_late};
        strategy.OnBar(context, "SPY", Timeframe::kH1, context.Add(kQuietBar));
        EXPECT_TRUE(context.tracked_orders.empty());
        EXPECT_EQ(context.custom_venue.cancels,
                  (std::vector<std::string>{"order-2", "stop-late"}));
        EXPECT_EQ(context.custom_venue.orders.size(), 2u);
        strategy.OnFill(
            context, SymbolFill("SPY", "exit-unseen", Side::kSell, "1", "12"));
        EXPECT_FALSE(strategy.BusyWithOrders());
    }

    // (d) Allocated equity (`allocation = 100`, `risk_fraction = 0.1`): an
    // unanswered exit settled via AwaitUnansweredExitFill (`Holding::kSold`)
    // marks the exit at the current bar close (8.01, a 25 USD loss on 5 shares
    // bought at 13.01), NOT at mEntryPrice (which would erase the loss), and a
    // partial entry closed unexpectedly while still kArmed also credits the
    // closed shares against mNetQuoteSpent.
    {
        auto params = FlattenAtClose();
        params.symbol = "SPY";
        params.quantity = D("200");
        params.risk_fraction = D("0.1");
        params.allocation = D("100");
        Breakout strategy(params);
        SymbolContext context;
        context.custom_venue.balances = {
            {"USD", D("10000"), D("10000"), D("0")}};
        // Arm first NR4: 0.1 * 100 = 10 risk / 2.03 = 4.9261 shares @ 13.01.
        strategy.OnBar(context, "SPY", Timeframe::kH1, context.bars.back());
        ASSERT_EQ(context.custom_venue.orders.size(), 1u);
        EXPECT_EQ(context.custom_venue.orders[0].quantity, D("4.9261"));

        context.custom_venue.positions = {PositionOf("SPY", "4.9261")};
        strategy.OnFill(context, SymbolFill("SPY", "order-1", Side::kBuy,
                                            "4.9261", "13.01"));
        context.custom_venue.cancel_result = trading::CancelOutcome::kCancelled;
        context.custom_venue.reject_category = types::ErrorCategory::kTimeout;
        strategy.OnSessionClosing(context, Hour(6));
        context.custom_venue.reject_category.reset();

        // Unanswered exit sold on the venue at a deep drop (close = 8.01);
        // ReconcileUnansweredClosers sees kSold -> kExiting, then 2 bars later
        // AwaitUnansweredExitFill settles flat at CurrentPrice = 8.01
        // (loss = 4.9261 * 5.00 = 24.6305 -> remaining allocation = 75.3695).
        context.custom_venue.positions.clear();
        strategy.OnBar(context, "SPY", Timeframe::kH1,
                       context.Add({"12", "14", "10", "12"}));
        strategy.OnBar(context, "SPY", Timeframe::kH1,
                       context.Add({"12", "15", "10", "12"}));
        strategy.OnBar(context, "SPY", Timeframe::kH1,
                       context.Add({"9", "11", "8", "8.01"}));
        EXPECT_FALSE(strategy.BusyWithOrders());

        // Late sell fill arriving after GoFlat() is NOT double-credited.
        strategy.OnFill(context, SymbolFill("SPY", "late-exit", Side::kSell,
                                            "4.9261", "8.01"));
        strategy.OnSessionOpen(context);

        // Feed a fresh NR4 setup at [11..13] (trigger 13.01, stop 10.98, dist
        // 2.03): sized from 75.3695 -> 0.1 * 75.3695 / 2.03 = 3.7127.
        const std::vector<std::array<const char*, 4>> nr4_bars = {
            {"12", "14", "10", "12"},
            {"12", "13", "10", "12"},
            {"12", "15", "10", "12"},
            {"12", "14", "10", "12"},
            {"12", "13", "11", "12"}};
        for (const auto& b : nr4_bars) {
            strategy.OnBar(context, "SPY", Timeframe::kH1, context.Add(b));
        }
        const auto& next_entry = context.custom_venue.orders.back();
        EXPECT_EQ(next_entry.side, Side::kBuy);
        EXPECT_EQ(next_entry.quantity, D("3.7127"));

        // Partial fill of 2.0 @ 13.01 while still kArmed, followed by an
        // unexpected external/risk-gate sell of 2.0 @ 11.01 (4.00 loss ->
        // remaining allocation = 71.3695), then Disarm on next bar.
        strategy.OnFill(
            context, SymbolFill("SPY", "order-3", Side::kBuy, "2", "13.01"));
        strategy.OnFill(
            context, SymbolFill("SPY", "ext-close", Side::kSell, "2", "11.01"));
        for (const auto& b : nr4_bars) {
            strategy.OnBar(context, "SPY", Timeframe::kH1, context.Add(b));
        }
        // 0.1 * 71.3695 / 2.03 = 3.5157 (< 3.7127, and far above what an
        // uncredited 2 x 13.01 = 26.02 phantom loss would have left: 2.4310).
        EXPECT_EQ(context.custom_venue.orders.back().quantity, D("3.5157"));
    }

    // (c) Both exit-late and stop-late are open: stop-late is cancelled and
    // exit-late is adopted.
    {
        Breakout strategy(FlattenAtClose());
        FakeContext context;
        HoldsBtc(context, "1");
        Feed(strategy, context);
        strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
        context.venue.cancel_result = trading::CancelOutcome::kCancelled;
        context.venue.reject_category = types::ErrorCategory::kTimeout;
        strategy.OnSessionClosing(context, Hour(6));
        context.venue.reject_category.reset();

        context.venue.open_orders = {
            OpenOrder("exit-late", Side::kSell, types::OrderType::kMarket, "1"),
            OpenOrder("stop-late", Side::kSell, types::OrderType::kStop, "1",
                      "10.98")};
        Feed(strategy, context, kQuietBar);
        EXPECT_EQ(context.tracked_orders,
                  std::vector<std::string>{"exit-late"});
        EXPECT_EQ(context.venue.cancels,
                  (std::vector<std::string>{"order-2", "stop-late"}));
        EXPECT_EQ(context.venue.orders.size(), 2u);
    }
}

TEST(Breakout, ARejectedPutBackStopKeepsTheUnansweredExitTracked) {
    // Unknown holding when the put-back stop (order-3) rejects: places no new
    // stop and keeps mUnansweredExit set so a later kSold does not resend.
    {
        Breakout strategy(FlattenAtClose());
        FakeContext context;
        HoldsBtc(context, "1");
        FlattenUnanswered(strategy, context);
        ASSERT_EQ(context.venue.orders.size(), 3u);  // stop order-3 put back

        context.venue.fail_balances = true;
        types::OrderStatus rejected;
        rejected.order_id = "order-3";
        rejected.state = types::OrderState::kRejected;
        strategy.OnOrderUpdate(context, rejected);
        EXPECT_EQ(context.venue.orders.size(), 3u);  // no stop on kUnknown
        EXPECT_TRUE(strategy.BusyWithOrders());

        context.venue.fail_balances = false;
        HoldsBtc(context, "0");  // the exit had filled
        Feed(strategy, context, kQuietBar);
        EXPECT_EQ(context.venue.orders.size(), 3u);  // no second market sell
    }

    // Still held when order-3 rejects: replaces it with order-4 while keeping
    // mUnansweredExit set; when the exit fills before the next bar, order-4 is
    // cancelled and no duplicate market sell is sent.
    {
        Breakout strategy(FlattenAtClose());
        FakeContext context;
        HoldsBtc(context, "1");
        FlattenUnanswered(strategy, context);
        ASSERT_EQ(context.venue.orders.size(), 3u);

        types::OrderStatus rejected;
        rejected.order_id = "order-3";
        rejected.state = types::OrderState::kRejected;
        strategy.OnOrderUpdate(context, rejected);
        ASSERT_EQ(context.venue.orders.size(), 4u);
        EXPECT_EQ(context.venue.orders[3].type, types::OrderType::kStop);

        HoldsBtc(context, "0");  // the unanswered exit filled meanwhile
        Feed(strategy, context, kQuietBar);
        EXPECT_EQ(context.venue.cancels,
                  (std::vector<std::string>{"order-2", "order-4"}));
        EXPECT_EQ(SellsFrom(context, 4), 0);
        strategy.OnFill(context, FillOf("exit-unseen", Side::kSell, "1", "12"));
        EXPECT_FALSE(strategy.BusyWithOrders());
    }
}

TEST(Breakout, ARefusedRetryOfAnUnansweredExitIsNotRepeated) {
    Breakout strategy(Params());
    FakeContext context;
    HoldsBtc(context, "1");
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    context.venue.reject_type = types::OrderType::kMarket;
    context.venue.reject_type_category = types::ErrorCategory::kTimeout;
    Feed(strategy, context, {"13", "15.5", "13", "15.2"});  // target: timeout
    context.venue.reject_type_category.reset();
    ASSERT_EQ(context.venue.orders.size(), 3u);  // the stop placed again
    // The retry on a bar below the target is refused outright: the long is
    // protected again, and the target exit is not tried on a quiet bar.
    Feed(strategy, context, kQuietBar);
    ASSERT_EQ(context.venue.orders.size(), 4u);
    EXPECT_EQ(context.venue.orders[3].type, types::OrderType::kStop);
    context.venue.reject_type.reset();
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.orders.size(), 4u);
}

TEST(Breakout, APairRefusedStopFirstIsNotPlacedAgain) {
    auto params = Params();
    params.resting_target = true;
    Breakout strategy(params);
    FakeContext context;
    context.venue.oco = true;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    context.venue.cancel_result = trading::CancelOutcome::kAlreadyClosed;
    types::OrderStatus status;
    status.state = types::OrderState::kRejected;
    status.order_id = "order-3";  // the stop's rejection first
    strategy.OnOrderUpdate(context, status);
    status.order_id = "order-2";
    strategy.OnOrderUpdate(context, status);
    ASSERT_EQ(context.venue.orders.size(), 4u);
    EXPECT_EQ(context.venue.orders[3].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.ocos.size(), 1u);
}

TEST(Breakout, AHalfPlacedPairIsTakenDown) {
    auto params = Params();
    params.resting_target = true;
    Breakout strategy(params);
    FakeContext context;
    context.venue.oco = true;
    context.venue.oco_limit_state = types::OrderState::kRejected;
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-3"});
    // The next bar tries the pair again.
    context.venue.oco_limit_state.reset();
    Feed(strategy, context, kQuietBar);
    EXPECT_EQ(context.venue.ocos.size(), 2u);
}

TEST(Breakout, ARefusedTargetLeavesTheStopAndTheClose) {
    auto params = Params();
    params.resting_target = true;
    Breakout strategy(params);
    FakeContext context;
    context.venue.oco = true;
    context.venue.oco_error = types::ErrorCategory::kWouldTake;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, types::OrderType::kStop);
    // Refused later, on arrival: the stop alone again.
    context.venue.oco_error.reset();
    FakeContext later;
    later.venue.oco = true;
    Breakout again(params);
    Feed(again, later);
    again.OnFill(later, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(later.venue.ocos.size(), 1u);
    types::OrderStatus status;
    status.order_id = "order-2";
    status.state = types::OrderState::kRejected;
    again.OnOrderUpdate(later, status);
    status.order_id = "order-3";
    again.OnOrderUpdate(later, status);
    ASSERT_EQ(later.venue.orders.size(), 4u);
    EXPECT_EQ(later.venue.orders[3].type, types::OrderType::kStop);
    EXPECT_EQ(later.venue.ocos.size(), 1u);
}

TEST(Breakout, ARaisedStopPlacesThePairAgain) {
    auto params = Params();
    params.resting_target = true;
    params.breakeven_r = D("0.5");
    Breakout strategy(params);
    FakeContext context;
    context.venue.oco = true;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    // 14.5 is past half the risk (2.03) above the entry, under the target.
    Feed(strategy, context, {"13.5", "14.6", "13.4", "14.5"});
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-3"});
    ASSERT_EQ(context.venue.ocos.size(), 2u);
    EXPECT_EQ(context.venue.ocos[1].stop_price, D("13.01"));
    EXPECT_EQ(context.venue.ocos[1].limit_price, D("15.01"));
}

TEST(Breakout, TheThrowbackLimitIsPostOnlyAtTheSetupsHigh) {
    Breakout strategy(Throwback());
    FakeContext context;
    Feed(strategy, context);  // the setup: watching, nothing placed
    EXPECT_TRUE(context.venue.orders.empty());
    Feed(strategy, context, {"12.5", "14", "12.4", "13.8"});
    ASSERT_EQ(context.venue.orders.size(), 1u);
    const auto& limit = context.venue.orders[0];
    EXPECT_EQ(limit.side, Side::kBuy);
    EXPECT_EQ(limit.type, types::OrderType::kLimit);
    EXPECT_EQ(limit.limit_price, D("13"));
    EXPECT_TRUE(limit.post_only);
    EXPECT_EQ(limit.quantity, D("1"));
}

TEST(Breakout, AThrowbackWithConfirmingClosesWaitsForAllOfThem) {
    auto params = Throwback();
    params.confirm = BreakoutParams::Confirm::kCloses;
    params.confirm_closes = 2;
    Breakout strategy(params);
    FakeContext context;
    Feed(strategy, context);
    Feed(strategy, context, {"12.5", "13.6", "12.4", "13.5"});  // one close
    EXPECT_TRUE(context.venue.orders.empty());
    Feed(strategy, context, {"13.5", "13.8", "13.2", "13.6"});  // two
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].type, types::OrderType::kLimit);
    EXPECT_EQ(context.venue.orders[0].limit_price, D("13"));
    EXPECT_TRUE(context.venue.orders[0].post_only);
}

// A rectangle over 8 bars: high 20, low 10 (zones at 19 and 11, the middle
// 15), touched at the top three times and at the bottom twice.
void RectangleBars(FakeContext& context) {
    context.bars.clear();
    for (const auto& b :
         std::vector<std::array<const char*, 4>>{{"16", "20", "15", "16"},
                                                 {"16", "19.5", "14", "15"},
                                                 {"15", "16", "10", "12"},
                                                 {"12", "18", "12", "17"},
                                                 {"17", "19", "13", "14"},
                                                 {"14", "15", "11", "13"},
                                                 {"13", "17", "12", "16"},
                                                 {"16", "19.2", "16", "18"}}) {
        context.Add(b);
    }
}

BreakoutParams RectangleParams() {
    auto params = Params();
    params.setup = BreakoutParams::Setup::kRectangle;
    params.range_bars = 8;
    return params;
}

TEST(Breakout, ARectangleArmsAboveItsResistance) {
    Breakout strategy(RectangleParams());
    FakeContext context;
    RectangleBars(context);
    Feed(strategy, context);
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[0].stop_price, D("20.01"));
}

TEST(Breakout, ARectangleNeedsItsTouches) {
    auto params = RectangleParams();
    params.min_touches = 3;  // the bottom has only two
    Breakout strategy(params);
    FakeContext context;
    RectangleBars(context);
    Feed(strategy, context);
    EXPECT_TRUE(context.venue.orders.empty());
}

TEST(Breakout, ARectangleCanRequireAShortfall) {
    auto params = RectangleParams();
    params.range_bars = 9;
    params.shortfall = true;
    const auto orders_after = [&](std::array<const char*, 4> last) {
        Breakout strategy(params);
        FakeContext context;
        RectangleBars(context);
        Feed(strategy, context, last);
        return context.venue.orders;
    };
    // Down to 15.5 after the last top touch: not below the middle.
    EXPECT_TRUE(orders_after({"18", "18", "15.5", "16"}).empty());
    // Down to 14.5, short of the bottom: a shortfall.
    const auto orders = orders_after({"18", "18", "14.5", "16"});
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders[0].stop_price, D("20.01"));
}

TEST(Breakout, APipeBottomBreaksAboveItsSecondBar) {
    auto params = Params();
    params.setup = BreakoutParams::Setup::kPipeBottom;
    params.decline_bars = 3;
    Breakout strategy(params);
    FakeContext context;
    context.bars.clear();
    for (int i = 0; i < 3; ++i) {
        context.Add({"11.5", "12", "11", "11.5"});
    }
    context.Add({"11.5", "11.5", "9", "9.2"});              // down to a new low
    Feed(strategy, context, {"9.2", "11", "9.1", "10.5"});  // and back up
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[0].stop_price, D("11.01"));
    // Filled: the stop is under the lower low, 9 less 10 bps.
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "11.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("8.99"));
}

types::Timestamp Day(int d) { return types::FromEpochSeconds(d * 86400); }

// Daily bars, day 0 first, on DailySession (open 04:30 to 06:30 UTC): every
// bar closes at midnight, after the market. Days 0-4 are Nr4Then's setup.
backtest::BacktestResult Daily(std::vector<std::array<const char*, 4>> after,
                               int end_day, BreakoutParams params = Params()) {
    std::vector<std::array<const char*, 4>> bars = {{"12", "14", "10", "12"},
                                                    {"12", "13", "10", "12"},
                                                    {"12", "15", "10", "12"},
                                                    {"12", "14", "10", "12"},
                                                    {"12", "13", "11", "12"}};
    bars.insert(bars.end(), after.begin(), after.end());
    auto data = std::make_shared<ReplayDataSource>();
    std::vector<types::Bar> series;
    for (std::size_t i = 0; i < bars.size(); ++i) {
        types::Bar bar;
        bar.open_time = Day(static_cast<int>(i));
        bar.open = D(bars[i][0]);
        bar.high = D(bars[i][1]);
        bar.low = D(bars[i][2]);
        bar.close = D(bars[i][3]);
        series.push_back(bar);
    }
    data->AddBars(kSymbol, Timeframe::kD1, std::move(series));
    data->SetSymbolInfo({kSymbol, D("0.01"), D("0.0001"), D("0.0001"), {}});
    data->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<DailySession>(), false));
    params.timeframe = Timeframe::kD1;
    auto options = Options(0);
    options.start = Day(4);
    options.end = Day(end_day);
    auto result = backtest::RunBacktest(
        data, std::make_unique<Breakout>(params), options);
    EXPECT_TRUE(result.has_value()) << result.error().ToString();
    return result ? *result : backtest::BacktestResult{};
}

// Day 4's NR4 closes at midnight: the buy-stop at 13.01 goes in at day 5's
// open, which is above it, so it fills there (13.5; the target 15.5). Day 6
// closes at 15.6, past the target, after the market: sold at day 7's open.
TEST(Breakout, DailyBarsEnterAndExitAtTheNextOpen) {
    const auto result = Daily({{"13.5", "14", "13.4", "13.8"},
                               {"13.8", "15.7", "13.5", "15.6"},
                               {"15.8", "16", "15.7", "15.9"}},
                              8);
    ASSERT_EQ(result.fills.size(), 2u);
    EXPECT_EQ(result.fills[0].side, Side::kBuy);
    EXPECT_EQ(result.fills[0].price, D("13.5"));
    EXPECT_EQ(result.fills[0].time, Day(5) + std::chrono::minutes(270));
    EXPECT_EQ(result.fills[1].side, Side::kSell);
    EXPECT_EQ(result.fills[1].price, D("15.8"));
    EXPECT_EQ(result.fills[1].time, Day(7) + std::chrono::minutes(270));
}

// In at day 5's open, 13.5 (stop 10.98, a risk of 2.52); day 6 closes at
// 16.1, a risk above, after the market: the stop moves to 13.5 at day 7's
// open, and day 7 falls through it.
TEST(Breakout, ADailyBreakevenStopMovesAtTheNextOpen) {
    auto params = Params();
    params.target_multiple = D("0");
    params.breakeven_r = D("1");
    const auto result = Daily({{"13.5", "14", "13.4", "13.8"},
                               {"13.8", "16.5", "13.5", "16.1"},
                               {"15", "15.2", "13", "13.2"}},
                              8, params);
    ASSERT_EQ(result.fills.size(), 2u);
    EXPECT_EQ(result.fills[1].side, Side::kSell);
    EXPECT_EQ(result.fills[1].price, D("13.5"));
    EXPECT_GE(result.fills[1].time, Day(7));
}

TEST(Breakout, ADailyEntryLastsOneSession) {
    // Day 5 stays under 13.01 (and, wide, is no new setup); the entry is
    // cancelled at its close, so day 6's rise through it buys nothing.
    const auto result =
        Daily({{"12.5", "12.9", "9", "10"}, {"10", "14", "9.8", "13.9"}}, 7);
    EXPECT_TRUE(result.fills.empty());
}

TEST(Breakout, ADailyEntryWithArmBarsLeftIsPlacedAgainAtTheNextOpen) {
    // Cancelled at day 5's close untriggered, placed again at day 6's open
    // (one of its two bars left), and filled on the way up through 13.01.
    auto params = Params();
    params.arm_bars = 2;
    const auto result = Daily(
        {{"12.5", "12.9", "9", "10"}, {"12.5", "14", "12", "13.5"}}, 7, params);
    ASSERT_EQ(result.fills.size(), 1u);
    EXPECT_EQ(result.fills[0].price, D("13.01"));
    EXPECT_GE(result.fills[0].time, Day(6));
}

TEST(Breakout, DailyConfirmingClosesBuyAtTheNextOpen) {
    // Days 5 and 6 close above 13.01; the watch spans the closes between,
    // and the market buy goes at day 7's open.
    auto params = Params();
    params.confirm = BreakoutParams::Confirm::kCloses;
    params.confirm_closes = 2;
    const auto result = Daily({{"12.5", "13.5", "12.4", "13.2"},
                               {"13.2", "13.8", "13.1", "13.6"},
                               {"14.2", "14.5", "14", "14.3"}},
                              8, params);
    ASSERT_EQ(result.fills.size(), 1u);
    EXPECT_EQ(result.fills[0].side, Side::kBuy);
    EXPECT_EQ(result.fills[0].price, D("14.2"));
    EXPECT_EQ(result.fills[0].time, Day(7) + std::chrono::minutes(270));
}

TEST(Breakout, ADailyThrowbackRestsFromTheNextOpen) {
    // Day 5 closes above 13.01: the limit at 13 goes in at day 6's open
    // (13.6, above it) and fills as a maker on day 6's dip to 12.9.
    auto params = Params();
    params.entry = BreakoutParams::Entry::kThrowback;
    const auto result = Daily(
        {{"12.5", "14", "12.4", "13.8"}, {"13.6", "13.9", "12.9", "13.5"}}, 7,
        params);
    ASSERT_EQ(result.fills.size(), 1u);
    EXPECT_EQ(result.fills[0].price, D("13"));
    EXPECT_EQ(result.fills[0].liquidity, types::Liquidity::kMaker);
}

TEST(Breakout, AFailedBreakdownBuysAboveTheBarBackInside) {
    auto params = Params();
    params.setup = BreakoutParams::Setup::kFailedBreakdown;
    params.range_bars = 4;
    params.reclaim_bars = 2;
    Breakout strategy(params);
    FakeContext context;
    context.bars.clear();
    for (int i = 0; i < 4; ++i) {
        context.Add({"11", "12", "10", "11"});  // the range: 10 to 12
    }
    context.Add({"10.5", "10.5", "9.5", "9.6"});  // closes below 10
    context.Add({"9.6", "10.2", "9.4", "9.8"});   // the false low, 9.4
    Feed(strategy, context, {"9.8", "10.6", "9.9", "10.4"});  // back inside
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[0].stop_price, D("10.61"));
    // Filled: the stop is under the false low, 9.4 less 10 bps.
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "10.61"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("9.39"));
}

TEST(Breakout, ADoubleBottomBuysAboveItsNeckline) {
    auto params = Params();
    params.setup = BreakoutParams::Setup::kMultipleBottom;
    params.range_bars = 8;
    params.swing_bars = 1;
    Breakout strategy(params);
    FakeContext context;
    context.bars.clear();
    for (const auto& b : std::vector<std::array<const char*, 4>>{
             {"13", "14", "12", "13"},
             {"12", "12", "10", "11"},  // the first low, 10
             {"11", "13", "11", "12.5"},
             {"12.5", "15", "13", "14"},  // the neckline, 15
             {"14", "14", "12", "12.5"},
             {"12", "11.5", "10.2", "11"},  // the second low, 10.2
             {"11", "12.5", "11", "12"}}) {
        context.Add(b);
    }
    Feed(strategy, context, {"12", "13", "11.5", "12.8"});
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[0].stop_price, D("15.01"));
    // Filled: the stop is under the lowest low, 10 less 10 bps.
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "15.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("9.99"));
}

// A market open from 04:00 to 08:00 UTC every day, so hourly bars start at
// the open.
class MorningSession : public types::TradingCalendar {
   public:
    std::optional<types::TradingDay> On(
        std::chrono::year_month_day date) const override {
        const types::Timestamp day{std::chrono::sys_days{date}};
        const auto open = day + std::chrono::hours(4);
        const auto close = day + std::chrono::hours(8);
        return types::TradingDay{open, open, close, close};
    }
    std::chrono::year_month_day DateAt(types::Timestamp t) const override {
        return std::chrono::year_month_day{
            std::chrono::floor<std::chrono::days>(t)};
    }
};

BreakoutParams OpeningRange() {
    auto params = Params();
    params.setup = BreakoutParams::Setup::kOpeningRange;
    params.opening_bars = 2;
    return params;
}

// Hours 0-3 are before the open and wider than anything after; hours 4 and 5
// are the opening range, high 12.5 and low 10: trigger 12.51, stop 9.99.
// Then `after`, from hour 6.
std::shared_ptr<ReplayDataSource> OpeningThen(
    std::vector<std::array<const char*, 4>> after) {
    std::vector<std::array<const char*, 4>> bars = {
        {"12", "20", "5", "12"},    {"12", "20", "5", "12"},
        {"12", "20", "5", "12"},    {"12", "20", "5", "12"},
        {"11", "12", "10", "11.5"}, {"11.5", "12.5", "10.5", "12"},
    };
    bars.insert(bars.end(), after.begin(), after.end());
    auto data = Bars(bars);
    data->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<MorningSession>(), false));
    return data;
}

TEST(Breakout, AnOpeningRangeBreakoutBuysAboveTheFirstBarsAndFlattens) {
    auto params = OpeningRange();
    params.arm_bars = 2;
    params.target_multiple = D("0");
    params.flatten_at_close = true;
    // Hour 6 stays inside; hour 7 breaks 12.51, the entry still armed.
    auto result =
        backtest::RunBacktest(OpeningThen({{"12", "12.4", "11", "12.2"},
                                           {"12.2", "13", "12.1", "12.8"},
                                           {"12.8", "12.8", "12.8", "12.8"}}),
                              std::make_unique<Breakout>(params), Options(9));
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 2u);
    EXPECT_EQ(result->fills[0].side, Side::kBuy);
    EXPECT_EQ(result->fills[0].price, D("12.51"));
    // Sold in the closing hook, 5 minutes before 08:00.
    EXPECT_EQ(result->fills[1].side, Side::kSell);
    EXPECT_EQ(result->fills[1].time, Hour(7) + std::chrono::minutes(55));
}

TEST(Breakout, AnOpeningRangeIsASetupOnceASession) {
    // The entry armed at 06:00 lasts one bar and hour 6 stays inside; hour
    // 7's break is not bought, since no later bar is a setup.
    auto result = backtest::RunBacktest(
        OpeningThen({{"12", "12.4", "11", "12.2"},
                     {"12.2", "13", "12.1", "12.8"},
                     {"12.8", "12.8", "12.8", "12.8"}}),
        std::make_unique<Breakout>(OpeningRange()), Options(9));
    ASSERT_OK(result);
    EXPECT_TRUE(result->fills.empty());
}

TEST(Breakout, EachSessionHasItsOwnOpeningRange) {
    // Day one's range (hours 4 and 5) is never broken. Day two's (hours 28
    // and 29) ranges 20 to 21, and hour 30 breaks 21.01.
    std::vector<std::array<const char*, 4>> after(
        22, {"11", "11", "11", "11"});  // hours 6-27
    after.push_back({"20", "21", "20", "20.5"});
    after.push_back({"20.5", "20.8", "20.2", "20.5"});
    after.push_back({"20.5", "22", "20.4", "21.8"});
    auto result = backtest::RunBacktest(
        OpeningThen(after), std::make_unique<Breakout>(OpeningRange()),
        Options(31));
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].price, D("21.01"));
    EXPECT_GE(result->fills[0].time, Hour(30));
}

TEST(Breakout, AnOpeningRangeOnAMarketThatNeverClosesIsTheUtcDays) {
    // Hours 0-23 are flat at 12 (the backtest starts at hour 4); the day's
    // first two bars (hours 24 and 25) range 11.5 to 12.5, and hour 26
    // breaks 12.51.
    std::vector<std::array<const char*, 4>> bars(24, {"12", "12", "12", "12"});
    bars.push_back({"12", "12.5", "11.5", "12"});
    bars.push_back({"12", "12.2", "11.8", "12"});
    bars.push_back({"12", "13", "12", "12.9"});
    auto result = backtest::RunBacktest(
        Bars(bars), std::make_unique<Breakout>(OpeningRange()), Options(27));
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].price, D("12.51"));
    EXPECT_GE(result->fills[0].time, Hour(26));
}

// In at 13.01 in hour 5 (stop 10.98: a risk of 2.03); hour 6 closes at
// 15.1, more than one risk above the entry; hour 7 falls back to 12.
std::shared_ptr<ReplayDataSource> UpThenBack() {
    return Nr4Then({{"12.5", "14", "12.4", "13.8"},
                    {"13.8", "15.5", "13.5", "15.1"},
                    {"15", "15", "12", "12.5"}});
}

BreakoutParams NoTarget() {
    auto p = Params();
    p.target_multiple = D("0");
    return p;
}

TEST(Breakout, WithoutAMovingStopTheFirstStopStays) {
    const auto trades = Backtest(UpThenBack(), NoTarget());
    ASSERT_EQ(trades.size(), 1u);  // 12 never reaches 10.98
}

TEST(Breakout, BreakevenRaisesTheStopToTheEntry) {
    auto params = NoTarget();
    params.breakeven_r = D("1");  // 15.1 >= 13.01 + 2.03
    const auto trades = Backtest(UpThenBack(), params);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[1].side, Side::kSell);
    EXPECT_EQ(trades[1].price, D("13.01"));
}

TEST(Breakout, BreakevenWaitsForTheMultipleOfTheRisk) {
    auto params = NoTarget();
    params.breakeven_r = D("1.5");  // 13.01 + 3.045 = 16.055: not reached
    EXPECT_EQ(Backtest(UpThenBack(), params).size(), 1u);
}

TEST(Breakout, ATrailingStopFollowsTheLowestRecentLow) {
    auto params = NoTarget();
    // Hours 5 and 6: lowest low 12.4, less 10 bps: 12.38.
    params.trail_bars = 2;
    const auto trades = Backtest(UpThenBack(), params);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[1].price, D("12.38"));
}

TEST(Breakout, TheHigherOfBreakevenAndTheTrailWins) {
    auto params = NoTarget();
    params.trail_bars = 2;
    params.breakeven_r = D("1");
    const auto trades = Backtest(UpThenBack(), params);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[1].price, D("13.01"));
}

// The NR4 at hour 4 has true ranges 3, 5, 4 and 2 behind it: over 2 bars,
// seeded (3 + 5) / 2 = 4, then 4, then 3. An ATR stop one ATR under the
// broken level, 13, is at 10.
BreakoutParams AtrStop(const char* multiple) {
    auto p = Params();
    p.atr_stop = D(multiple);
    p.atr_bars = 2;
    return p;
}

TEST(Breakout, AnAtrStopSitsThatManyAtrsUnderTheBrokenLevel) {
    // In at 13.01 in hour 5; hour 6 dips to 10.5, through the setup-low stop
    // (10.98) but not the ATR one (10); hour 7 falls through 10.
    const auto data = Nr4Then({{"12.5", "14", "12.4", "13.8"},
                               {"13", "13.2", "10.5", "11"},
                               {"11", "11", "9.5", "10"}});
    const auto trades = Backtest(data, AtrStop("1"));
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[1].side, Side::kSell);
    EXPECT_EQ(trades[1].price, D("10"));
    // Half an ATR: 13 - 1.5 = 11.5, hit in hour 6.
    const auto tighter = Backtest(data, AtrStop("0.5"));
    ASSERT_EQ(tighter.size(), 2u);
    EXPECT_EQ(tighter[1].price, D("11.5"));
}

TEST(Breakout, BreakevenMeasuresTheRiskFromTheAtrStop) {
    // UpThenBack: in at 13.01, hour 6 closes at 15.1. Against the setup-low
    // stop (risk 2.03) that is one risk up, and breakeven sells at 13.01 in
    // hour 7; against the ATR stop at 10 (risk 3.01) it is not, so the
    // position is held through hour 7's dip to 12.
    auto params = AtrStop("1");
    params.target_multiple = D("0");
    params.breakeven_r = D("1");
    EXPECT_EQ(Backtest(UpThenBack(), params).size(), 1u);
}

TEST(Breakout, AnAtrStopWiderThanThePriceArmsNothing) {
    // 13 - 5 * 3 is below zero.
    EXPECT_TRUE(
        Backtest(Nr4Then({{"12.5", "14", "12.4", "13.8"}}), AtrStop("5"))
            .empty());
}

TEST(Breakout, AnAtrStopAsksForSixPeriodsOfWarmup) {
    auto params = Params();
    params.atr_stop = D("2");
    EXPECT_EQ(Breakout(params).Needs().warmup_bars, 85u);  // 6 * 14 + 1
}

TEST(Breakout, TrailAtrAsksForSixPeriodsOfWarmup) {
    auto params = Params();
    params.trail_bars = 22;
    EXPECT_EQ(Breakout(params).Needs().warmup_bars, 22u);
    params.trail_atr = D("3");
    EXPECT_EQ(Breakout(params).Needs().warmup_bars, 85u);  // 6 * 14 + 1
    params.atr_bars = 3;
    EXPECT_EQ(Breakout(params).Needs().warmup_bars, 22u);  // max(22, 19)
}

TEST(Breakout,
     ChandelierTrailRaisesFromHighestCloseAndNeverLowersOrCrossesClose) {
    // FakeContext hours 0..4 have 2-bar ATR = 3; NR4 arms at 13.01 with
    // setup-low initial stop 10.98 (atr_stop = 0).
    auto params = NoTarget();
    params.atr_bars = 2;
    params.trail_bars = 4;
    params.trail_atr = D("1.5");
    Breakout strategy(params);
    FakeContext context;
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context);  // order-1: buy-stop 13.01
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("10.98"));

    // Hour 5: TR = 3.1, ATR = 3.05, highest close = 15.0; 15.0 - 1.5 * 3.05 =
    // 10.425 -> 10.42 <= 10.98, so the initial stop stays.
    Feed(strategy, context, {"12.8", "15.1", "12.8", "15.0"});
    EXPECT_EQ(context.venue.orders.size(), 2u);

    // Hour 6: TR = 2.1, ATR = 2.575, highest close = 16.5; 16.5 - 1.5 * 2.575
    // = 12.6375 -> rounded down to 12.63 (not 12.64, and without
    // stop_buffer_bps).
    Feed(strategy, context, {"15.0", "16.7", "14.6", "16.5"});
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-2"});
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[2].stop_price, D("12.63"));

    // Hour 7: pullback to 14.0 with wide range (TR = 4.0, ATR = 3.2875 ->
    // candidate 11.56): never lowers the resting stop.
    Feed(strategy, context, {"16.4", "17.0", "13.0", "14.0"});
    EXPECT_EQ(context.venue.orders.size(), 3u);

    // Hour 8: closes at 13.35 while 16.5 is still in the 4-bar window (TR =
    // 0.9, ATR = 2.09375 -> candidate 16.5 - 3.140625 = 13.359375 -> 13.35 ==
    // bar.close): never places a sell-stop at or above bar.close.
    Feed(strategy, context, {"13.35", "13.35", "13.1", "13.35"});
    EXPECT_EQ(context.venue.orders.size(), 3u);

    // Hour 9: closes lower at 13.2 with narrow range (hours 6..9 still hold
    // 16.5; TR = 0.25, ATR = 1.171875 -> candidate 14.74 > 13.2): still >=
    // bar.close, so still held at 12.63.
    Feed(strategy, context, {"13.3", "13.35", "13.1", "13.2"});
    EXPECT_EQ(context.venue.orders.size(), 3u);

    // Hour 10: closes at 16.0 (hours 7..10 highest close = 16.0; TR = 2.8, ATR
    // = 1.9859375 -> 16.0 - 2.97890625 = 13.02109375 -> 13.02 < 16.0): raised
    // from 12.63 to 13.02.
    Feed(strategy, context, {"13.5", "16.0", "13.5", "16.0"});
    ASSERT_EQ(context.venue.orders.size(), 4u);
    EXPECT_EQ(context.venue.orders[3].stop_price, D("13.02"));
}

TEST(Breakout, ChandelierTrailInteractsWithBreakevenAndRestingTarget) {
    // UpThenBack: in at 13.01 (stop 10.98, risk 2.03); hour 5 ATR = 2.5,
    // hour 6 closes at 15.1 with ATR = 2.25.
    // 1. Chandelier alone (trail_atr = 1.2 -> 15.1 - 2.7 = 12.4) sells at
    // 12.4 in hour 7.
    auto trail = NoTarget();
    trail.atr_bars = 2;
    trail.trail_bars = 2;
    trail.trail_atr = D("1.2");
    const auto trail_trades = Backtest(UpThenBack(), trail);
    ASSERT_EQ(trail_trades.size(), 2u);
    EXPECT_EQ(trail_trades[1].price, D("12.4"));

    // 2. With breakeven_r = 1 (13.01 > 12.4), breakeven wins.
    auto even_wins = trail;
    even_wins.breakeven_r = D("1");
    const auto even_trades = Backtest(UpThenBack(), even_wins);
    ASSERT_EQ(even_trades.size(), 2u);
    EXPECT_EQ(even_trades[1].price, D("13.01"));

    // 3. With tighter trail_atr = 0.8 (15.1 - 1.8 = 13.3 > 13.01), chandelier
    // beats breakeven.
    auto trail_wins = even_wins;
    trail_wins.trail_atr = D("0.8");
    const auto tighter_trades = Backtest(UpThenBack(), trail_wins);
    ASSERT_EQ(tighter_trades.size(), 2u);
    EXPECT_EQ(tighter_trades[1].price, D("13.3"));

    // 4. A pre-entry spike still inside trail_bars that puts the chandelier
    // candidate >= bar.close must not suppress a valid breakeven raise.
    auto pre_spike = NoTarget();
    pre_spike.atr_bars = 2;
    pre_spike.trail_bars = 6;
    pre_spike.trail_atr = D("0.5");
    pre_spike.breakeven_r = D("1");
    FakeContext spike_ctx;
    spike_ctx.bars.clear();
    spike_ctx.Add({"30", "31", "26", "30"});  // pre-entry high close of 30
    spike_ctx.Add({"12", "15", "10", "12"});
    spike_ctx.Add({"12", "16", "10", "12"});
    spike_ctx.Add({"12", "15", "10", "12"});
    spike_ctx.Add({"12", "13", "11", "12"});  // NR4
    spike_ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Breakout spike_strategy(pre_spike);
    Feed(spike_strategy, spike_ctx);
    spike_strategy.OnFill(spike_ctx,
                          FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(spike_ctx.venue.orders.size(), 2u);
    // Close 15.1 triggers breakeven (13.01 < 15.1), while 6-bar highest close
    // is 30 so chandelier candidate (> 25) exceeds bar.close: stop still
    // moves to 13.01.
    Feed(spike_strategy, spike_ctx, {"13.5", "15.5", "13.5", "15.1"});
    ASSERT_EQ(spike_ctx.venue.orders.size(), 3u);
    EXPECT_EQ(spike_ctx.venue.orders[2].stop_price, D("13.01"));

    // 5. With resting_target = true, raising the chandelier stop cancels the
    // old OCO pair and places a new OCO pair at the same target and new stop.
    auto oco_params = Params();
    oco_params.target_multiple = D("3");  // target: 13.01 + 6 = 19.01
    oco_params.resting_target = true;
    oco_params.atr_bars = 2;
    oco_params.trail_bars = 4;
    oco_params.trail_atr = D("1.5");
    Breakout oco_strategy(oco_params);
    FakeContext oco_ctx;
    oco_ctx.venue.oco = true;
    oco_ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(oco_strategy, oco_ctx);  // order-1
    oco_strategy.OnFill(oco_ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(oco_ctx.venue.orders.size(), 3u);  // order-2 limit, order-3 stop
    EXPECT_EQ(oco_ctx.venue.orders[1].limit_price, D("19.01"));
    EXPECT_EQ(oco_ctx.venue.orders[2].stop_price, D("10.98"));

    Feed(oco_strategy, oco_ctx, {"12.8", "15.1", "12.8", "15.0"});
    EXPECT_EQ(oco_ctx.venue.orders.size(), 3u);
    Feed(oco_strategy, oco_ctx, {"15.0", "16.7", "14.6", "16.5"});
    EXPECT_EQ(oco_ctx.venue.cancels, std::vector<std::string>{"order-3"});
    ASSERT_EQ(oco_ctx.venue.orders.size(), 5u);
    EXPECT_EQ(oco_ctx.venue.orders[3].type, types::OrderType::kLimit);
    EXPECT_EQ(oco_ctx.venue.orders[3].limit_price, D("19.01"));
    EXPECT_EQ(oco_ctx.venue.orders[4].type, types::OrderType::kStop);
    EXPECT_EQ(oco_ctx.venue.orders[4].stop_price, D("12.63"));
}

TEST(Breakout, ChandelierTrailSkipsNonPositiveStopLevels) {
    // 1. Wide trail_atr on a normal trade (15.0 - 6 * 3.05 < 0) leaves the
    // existing positive stop untouched.
    auto wide = NoTarget();
    wide.atr_bars = 2;
    wide.trail_bars = 3;
    wide.trail_atr = D("6");
    Breakout strategy(wide);
    FakeContext context;
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context);
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13.01"));
    Feed(strategy, context, {"12.8", "15.1", "12.8", "15.0"});
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("10.98"));

    // 2. Even when mLevels->stop starts negative (stop_buffer_bps > 10000), a
    // negative, zero, or sub-tick raw chandelier level (rounding down to 0) is
    // skipped rather than placing a <= 0 stop on the venue.
    auto neg_base = NoTarget();
    neg_base.stop_buffer_bps = D("11000");  // initial stop: -1.10
    neg_base.atr_bars = 2;
    neg_base.trail_bars = 2;
    neg_base.trail_atr = D("5");
    Breakout guarded(neg_base);
    FakeContext guard_ctx;
    guard_ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(guarded, guard_ctx);
    guarded.OnFill(guard_ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(guard_ctx.venue.orders.size(), 2u);
    EXPECT_EQ(guard_ctx.venue.orders[1].stop_price, D("-1.10"));

    // TR = 3.0 -> ATR = 3.0; close 14.5 -> raw = -0.50 (> -1.10, skipped).
    Feed(guarded, guard_ctx, {"12.0", "15.0", "12.0", "14.5"});
    EXPECT_EQ(guard_ctx.venue.orders.size(), 2u);

    // TR = 3.0 -> ATR = 3.0; close 15.004 -> raw = 0.004, rounds down to 0.00
    // (> -1.10, still skipped!).
    Feed(guarded, guard_ctx, {"14.5", "16.0", "13.0", "15.004"});
    EXPECT_EQ(guard_ctx.venue.orders.size(), 2u);

    // TR = 3.0 -> ATR = 3.0; close 15.02 -> raw = 0.02, rounds to 0.02 (> 0:
    // now placed!).
    Feed(guarded, guard_ctx, {"15.0", "16.5", "13.5", "15.02"});
    ASSERT_EQ(guard_ctx.venue.orders.size(), 3u);
    EXPECT_EQ(guard_ctx.venue.orders[2].stop_price, D("0.02"));
}

// Hourly bars with volume: {open, high, low, close, volume}.
std::shared_ptr<ReplayDataSource> VolumeBars(
    const std::vector<std::array<const char*, 5>>& bars) {
    auto data = std::make_shared<ReplayDataSource>();
    std::vector<types::Bar> series;
    for (std::size_t i = 0; i < bars.size(); ++i) {
        types::Bar bar;
        bar.open_time = Hour(static_cast<int>(i));
        bar.open = D(bars[i][0]);
        bar.high = D(bars[i][1]);
        bar.low = D(bars[i][2]);
        bar.close = D(bars[i][3]);
        bar.volume = D(bars[i][4]);
        series.push_back(bar);
    }
    data->AddBars(kSymbol, Timeframe::kH1, std::move(series));
    data->SetSymbolInfo({kSymbol, D("0.01"), D("0.0001"), D("0.0001"), {}});
    return data;
}

// The NR4 of Nr4Then on 10 a bar; hour 5 closes above 13.01 on 15, hour 6 on
// 30 (the three before average 11.67: twice that is 23.33).
std::shared_ptr<ReplayDataSource> BreakoutVolumes() {
    return VolumeBars({{"12", "14", "10", "12", "10"},
                       {"12", "13", "10", "12", "10"},
                       {"12", "15", "10", "12", "10"},
                       {"12", "14", "10", "12", "10"},
                       {"12", "13", "11", "12", "10"},
                       {"12.5", "13.5", "12.4", "13.2", "15"},
                       {"13.2", "13.6", "13.1", "13.5", "30"},
                       {"13.6", "13.8", "13.4", "13.7", "10"}});
}

BreakoutParams OnVolume() {
    auto p = Params();
    p.confirm = BreakoutParams::Confirm::kCloses;
    p.confirm_closes = 1;
    p.arm_bars = 3;
    p.volume_ratio = D("2");
    p.volume_bars = 3;
    return p;
}

TEST(Breakout, WithoutVolumeTheFirstCloseAboveConfirms) {
    auto params = OnVolume();
    params.volume_ratio = D("0");
    const auto trades = Backtest(BreakoutVolumes(), params);
    ASSERT_GE(trades.size(), 1u);
    EXPECT_EQ(trades[0].price, D("13.2"));  // hour 6's open
}

TEST(Breakout, AVolumeRatioWaitsForACloseOnEnoughVolume) {
    const auto trades = Backtest(BreakoutVolumes(), OnVolume());
    ASSERT_GE(trades.size(), 1u);
    EXPECT_EQ(trades[0].side, Side::kBuy);
    EXPECT_EQ(trades[0].price, D("13.6"));  // hour 7's open
}

TEST(Breakout, ACloseOnLowVolumeIsNotABreakout) {
    auto params = OnVolume();
    params.arm_bars = 1;  // only hour 5's close could confirm
    EXPECT_TRUE(Backtest(BreakoutVolumes(), params).empty());
}

TEST(Breakout, AnInverseHeadAndShouldersBuysAboveItsNeckline) {
    auto params = Params();
    params.setup = BreakoutParams::Setup::kInverseHeadShoulders;
    params.range_bars = 12;
    params.swing_bars = 1;
    Breakout strategy(params);
    FakeContext context;
    context.bars.clear();
    // Shoulders at 10 and 10.2, the head at 8, and a neckline falling from 15
    // to 14 (0.25 a bar): 12.75 on the bar after the newest, under that bar's
    // high of 12.9, which the entry goes above instead.
    for (const auto& b :
         std::vector<std::array<const char*, 4>>{{"13", "14", "12", "13"},
                                                 {"12", "12", "10", "11"},
                                                 {"11", "13", "11", "12"},
                                                 {"13", "15", "13", "14"},
                                                 {"14", "13", "11", "12"},
                                                 {"12", "11", "8", "9"},
                                                 {"9", "13", "10", "12"},
                                                 {"12", "14", "12", "13"},
                                                 {"13", "13", "11", "12"},
                                                 {"12", "12", "10.2", "11"},
                                                 {"11", "13", "11", "12"}}) {
        context.Add(b);
    }
    Feed(strategy, context, {"12", "12.9", "12.5", "12.8"});
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[0].stop_price, D("12.91"));
    // Filled: the stop is under the head, 8 less 10 bps.
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "12.91"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("7.99"));
}

TEST(Breakout, AnInverseHeadAndShouldersRoundsItsNecklineUpToTheTick) {
    auto params = Params();
    params.setup = BreakoutParams::Setup::kInverseHeadShoulders;
    params.range_bars = 12;
    params.swing_bars = 1;
    Breakout strategy(params);
    FakeContext context;
    context.bars.clear();
    // A neckline rising from 14 to 15.01: 16.2725 at the next bar.
    for (const auto& b :
         std::vector<std::array<const char*, 4>>{{"13", "14", "12", "13"},
                                                 {"12", "12", "10", "11"},
                                                 {"11", "13", "11", "12"},
                                                 {"13", "14", "13", "13.5"},
                                                 {"13.5", "13", "11", "12"},
                                                 {"12", "11", "8", "9"},
                                                 {"9", "13", "10", "12"},
                                                 {"12", "15.01", "12", "13"},
                                                 {"13", "13", "11", "12"},
                                                 {"12", "12", "10.2", "11"},
                                                 {"11", "13", "11", "12"}}) {
        context.Add(b);
    }
    Feed(strategy, context, {"12", "14", "12.5", "13.5"});
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].stop_price, D("16.29"));  // 16.28 + tick
}

TEST(Breakout, AnAscendingTriangleBuysAboveItsResistance) {
    auto params = Params();
    params.setup = BreakoutParams::Setup::kTriangle;
    params.range_bars = 9;
    params.swing_bars = 1;
    Breakout strategy(params);
    FakeContext context;
    context.bars.clear();
    // Highs of 14.9 and 15, then lows rising from 11.5 to 12.5.
    for (const auto& b :
         std::vector<std::array<const char*, 4>>{{"12", "13", "11", "12"},
                                                 {"13", "15", "13", "14"},
                                                 {"13", "13", "10", "11"},
                                                 {"12", "14.9", "12", "14"},
                                                 {"13", "13.5", "11.5", "12"},
                                                 {"13", "15", "13", "14"},
                                                 {"14", "14", "12.5", "13"},
                                                 {"13", "14.5", "13", "14"}}) {
        context.Add(b);
    }
    Feed(strategy, context, {"14", "14.6", "13.5", "14.2"});
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].stop_price, D("15.01"));
    // Filled: the stop is under the newest swing low, 12.5 less 10 bps.
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "15.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("12.48"));
}

TEST(Breakout, ACupAndHandleBuysAboveItsRightRim) {
    auto params = Params();
    params.setup = BreakoutParams::Setup::kCupHandle;
    params.range_bars = 12;
    params.swing_bars = 1;
    Breakout strategy(params);
    FakeContext context;
    context.bars.clear();
    // Rims of 15 and 15.1, a rounded cup to 10, a handle down to 13.6.
    for (const auto& b : std::vector<std::array<const char*, 4>>{
             {"11", "12", "10", "11"},
             {"14", "15", "13", "14"},
             {"13", "14", "12", "13"},
             {"12", "13", "11", "12"},
             {"11", "12", "10.2", "11"},
             {"11", "11.8", "10", "11"},
             {"11", "12", "10.1", "11"},
             {"12", "13", "11", "12"},
             {"13", "14", "12", "13"},
             {"14", "15.1", "13.5", "14"},
             {"14", "14.5", "13.6", "14"}}) {
        context.Add(b);
    }
    Feed(strategy, context, {"14", "14.8", "14", "14.5"});
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].stop_price, D("15.11"));
    // Filled: the stop is under the handle, 13.6 less 10 bps.
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "15.11"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("13.58"));
}

TEST(Breakout, AFairValueGapBuysAboveTheThirdBarAndStopsUnderTheGap) {
    auto params = Params();
    params.setup = BreakoutParams::Setup::kFairValueGap;
    Breakout strategy(params);
    EXPECT_EQ(strategy.Needs().warmup_bars, 3u);
    FakeContext context;
    context.bars.clear();
    // Middle bar's high (17) exceeds the third bar's high (16): the stop-entry
    // still triggers one tick above the third bar's high (16.01), while the
    // height spans the full 3-bar range (17 - 10 = 7).
    context.Add({"10.5", "12", "10", "11.5"});  // first bar: high 12, low 10
    context.Add({"11.5", "17", "11", "15"});    // impulse bar: high 17
    Feed(strategy, context, {"15", "16", "13", "15.5"});  // low 13 > 12
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[0].stop_price, D("16.01"));
    // Filled at 16.01: the stop is under the gap's bottom (12 less 10 bps =
    // 11.98), and the target is 16.01 + 7 = 23.01.
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "16.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("11.98"));
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context, {"16.5", "23.1", "16.5", "23.01"});
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[2].side, Side::kSell);
}

TEST(Breakout, AFairValueGapThrowbackRestsAtTheTopOfTheGapOnTheThirdBar) {
    auto params = Throwback();
    params.setup = BreakoutParams::Setup::kFairValueGap;
    Breakout strategy(params);
    FakeContext context;
    context.bars.clear();
    context.Add({"10.5", "12", "10", "11.5"});
    context.Add({"11.5", "15", "11", "14.5"});
    Feed(strategy, context, {"14.5", "16", "13", "15.5"});
    // The third bar's close (15.5) already cleared the gap's top (13): the
    // post-only limit buy at 13 rests at once, without waiting a fourth bar.
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].type, types::OrderType::kLimit);
    EXPECT_EQ(context.venue.orders[0].limit_price, D("13"));
    EXPECT_TRUE(context.venue.orders[0].post_only);
    // Filled on a pullback to 13: stop at 11.98 (under 12), target at 13 + 6
    // = 19.
    strategy.OnFill(context, FillOf("order-1", Side::kBuy, "1", "13"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("11.98"));
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context, {"14", "19.2", "14", "19"});
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[2].side, Side::kSell);
}

TEST(Breakout, AFairValueGapNarrowerThanMinGapBpsIsNoSetup) {
    // The gap is 12 to 13: 1 / 13 of its top, about 769 bps.
    for (const auto& [bps, armed] : std::vector<std::pair<const char*, bool>>{
             {"760", true}, {"780", false}}) {
        auto params = Throwback();
        params.setup = BreakoutParams::Setup::kFairValueGap;
        params.min_gap_bps = D(bps);
        Breakout strategy(params);
        FakeContext context;
        context.bars.clear();
        context.Add({"10.5", "12", "10", "11.5"});
        context.Add({"11.5", "15", "11", "14.5"});
        Feed(strategy, context, {"14.5", "16", "13", "15.5"});
        EXPECT_EQ(context.venue.orders.size(), armed ? 1u : 0u) << bps;
    }
    auto bad = Throwback();
    bad.setup = BreakoutParams::Setup::kFairValueGap;
    bad.min_gap_bps = D("-1");
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
}

TEST(Breakout,
     AFairValueGapThrowbackKeepsArmBarsWhenTheThirdBarDoesNotConfirm) {
    // Third bar closes on its low (13, not above trigger 13.01): with the
    // default arm_bars = 1, the fourth bar still gets its bar to confirm.
    auto params = Throwback();
    params.setup = BreakoutParams::Setup::kFairValueGap;
    Breakout strategy(params);
    FakeContext context;
    context.bars.clear();
    context.Add({"10.5", "12", "10", "11.5"});
    context.Add({"11.5", "15", "11", "14.5"});
    Feed(strategy, context, {"14.5", "16", "13", "13"});
    EXPECT_TRUE(context.venue.orders.empty());
    // Fourth bar closes above 13.01 (and has low 12.5, so not a new FVG):
    // confirms and arms the throwback limit at 13.
    Feed(strategy, context, {"13", "14", "12.5", "13.5"});
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].type, types::OrderType::kLimit);
    EXPECT_EQ(context.venue.orders[0].limit_price, D("13"));

    // confirm = percent (0.5% above 13 -> trigger 13.07): a third close at
    // 13.05 does not confirm yet, and the fourth bar's close at 13.2 does.
    auto pct_params = params;
    pct_params.confirm = BreakoutParams::Confirm::kPercent;
    Breakout pct_strategy(pct_params);
    FakeContext pct_ctx;
    pct_ctx.bars.clear();
    pct_ctx.Add({"10.5", "12", "10", "11.5"});
    pct_ctx.Add({"11.5", "15", "11", "14.5"});
    Feed(pct_strategy, pct_ctx, {"14.5", "16", "13", "13.05"});
    EXPECT_TRUE(pct_ctx.venue.orders.empty());
    Feed(pct_strategy, pct_ctx, {"13.05", "13.5", "12.5", "13.2"});
    ASSERT_EQ(pct_ctx.venue.orders.size(), 1u);
    EXPECT_EQ(pct_ctx.venue.orders[0].limit_price, D("13"));
}

TEST(Breakout,
     AFairValueGapThrowbackCountsConfirmingClosesAndVolumeFromTheThirdBar) {
    // confirm = closes (2 closes): the third bar is close 1, the fourth is
    // close 2, and the throwback limit rests on the fourth bar.
    auto params = Throwback();
    params.setup = BreakoutParams::Setup::kFairValueGap;
    params.confirm = BreakoutParams::Confirm::kCloses;
    params.confirm_closes = 2;
    Breakout strategy(params);
    FakeContext context;
    context.bars.clear();
    context.Add({"10.5", "12", "10", "11.5"});
    context.Add({"11.5", "15", "11", "14.5"});
    Feed(strategy, context, {"14.5", "16", "13", "15.5"});
    EXPECT_TRUE(context.venue.orders.empty());
    Feed(strategy, context, {"15.5", "15.8", "13.5", "14"});
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].limit_price, D("13"));

    // volume_ratio: judged on the third bar when it confirms.
    auto vol_params = Throwback();
    vol_params.setup = BreakoutParams::Setup::kFairValueGap;
    vol_params.volume_ratio = D("2");
    vol_params.volume_bars = 2;
    FakeContext low_vol;
    low_vol.bars.clear();
    auto add_vol = [](FakeContext& ctx, std::array<const char*, 4> b,
                      const char* v) {
        ctx.Add(b);
        ctx.bars.back().volume = D(v);
        return ctx.bars.back();
    };
    add_vol(low_vol, {"10.5", "12", "10", "11.5"}, "100");
    add_vol(low_vol, {"11.5", "15", "11", "14.5"}, "100");
    Breakout low_strategy(vol_params);
    low_strategy.OnBar(
        low_vol, kSymbol, Timeframe::kH1,
        add_vol(low_vol, {"14.5", "16", "13", "15.5"}, "150"));  // < 2x 100
    EXPECT_TRUE(low_vol.venue.orders.empty());

    FakeContext high_vol;
    high_vol.bars.clear();
    add_vol(high_vol, {"10.5", "12", "10", "11.5"}, "100");
    add_vol(high_vol, {"11.5", "15", "11", "14.5"}, "100");
    Breakout high_strategy(vol_params);
    high_strategy.OnBar(
        high_vol, kSymbol, Timeframe::kH1,
        add_vol(high_vol, {"14.5", "16", "13", "15.5"}, "200"));  // >= 2x 100
    ASSERT_EQ(high_vol.venue.orders.size(), 1u);
    EXPECT_EQ(high_vol.venue.orders[0].limit_price, D("13"));
}

TEST(Breakout, ADailyFairValueGapThrowbackRestsFromTheNextOpen) {
    // Days 3, 4, 5 form a fair value gap (day 3 high 14, day 5 low 14.5, close
    // 15.5): the throwback limit at 14.5 pends at day 5's midnight close,
    // goes in at day 6's open (15, above 14.5), and fills as a maker on day
    // 6's dip to 14.2.
    auto params = Throwback();
    params.setup = BreakoutParams::Setup::kFairValueGap;
    const auto result =
        Daily({{"14.5", "16", "14.5", "15.5"}, {"15", "15.2", "14.2", "14.8"}},
              7, params);
    ASSERT_EQ(result.fills.size(), 1u);
    EXPECT_EQ(result.fills[0].side, Side::kBuy);
    EXPECT_EQ(result.fills[0].price, D("14.5"));
    EXPECT_EQ(result.fills[0].liquidity, types::Liquidity::kMaker);
}

TEST(Breakout, RefusesBadParameters) {
    auto bad = Params();
    bad.quantity = D("0");
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.atr_stop = D("-1");
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.atr_bars = 0;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.nr_bars = 1;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.target_multiple = D("-1");
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.arm_bars = 0;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Throwback();
    bad.throwback_bars = 0;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.bottoms = 4;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.swing_bars = 0;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.setup = BreakoutParams::Setup::kMultipleBottom;
    bad.range_bars = 7;  // a double at swing_bars 2 needs 8
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.range_bars = 8;
    EXPECT_NO_THROW(Breakout{bad});
    bad.setup = BreakoutParams::Setup::kInverseHeadShoulders;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);  // needs 11
    bad.range_bars = 11;
    EXPECT_NO_THROW(Breakout{bad});
    bad.setup = BreakoutParams::Setup::kTriangle;
    bad.range_bars = 8;  // TriangleBars(2, 2) is 9
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.range_bars = 9;
    EXPECT_NO_THROW(Breakout{bad});
    bad.min_touches = 1;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.setup = BreakoutParams::Setup::kCupHandle;
    bad.range_bars = 9;  // CupHandleBars(2) is 10
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.range_bars = 10;
    EXPECT_NO_THROW(Breakout{bad});
    bad = Params();
    bad.reclaim_bars = 0;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.decline_bars = 0;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = RectangleParams();
    bad.min_touches = 0;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = RectangleParams();
    bad.touch_zone = D("0");
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = OpeningRange();
    bad.opening_bars = 0;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = OpeningRange();
    bad.timeframe = Timeframe::kD1;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.volume_ratio = D("2");  // a buy-stop entry
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.confirm = BreakoutParams::Confirm::kCloses;
    EXPECT_NO_THROW(Breakout{bad});
    bad.volume_bars = 0;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.breakeven_r = D("-1");
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.trail_atr = D("-0.5");
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.trail_bars = 22;
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.trail_atr = D("3");  // requires trail_bars > 0
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.trail_bars = 22;
    EXPECT_NO_THROW(Breakout{bad});
    bad = Params();
    bad.risk_fraction = D("-0.01");
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.risk_fraction = D("0.11");  // above 0.1
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.risk_fraction = D("0.1");
    EXPECT_NO_THROW(Breakout{bad});
    bad.risk_per_trade = D("10");  // exclusive with risk_fraction
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad = Params();
    bad.allocation = D("1000");  // needs risk_fraction or target_vol
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.risk_fraction = D("0.02");
    EXPECT_NO_THROW(Breakout{bad});
    bad.target_vol = D("0.25");  // exclusive with risk_fraction
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.risk_fraction = types::Decimal();
    EXPECT_NO_THROW(Breakout{bad});  // allocation + target_vol is valid
    bad.quantity = types::Decimal();
    EXPECT_NO_THROW(Breakout{bad});  // uncapped quantity with target_vol
    bad.quantity = D("-1");
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.quantity = types::Decimal();
    bad.target_vol = D("-0.2");  // reports negative target_vol, not quantity
    try {
        [[maybe_unused]] const Breakout built{bad};
        FAIL() << "expected invalid_argument";
    } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string(e.what()).find("target_vol"), std::string::npos)
            << e.what();
    }
    bad.target_vol = D("0.25");
    bad.quantity = D("10");
    bad.risk_per_trade = D("5");  // exclusive with target_vol
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
    bad.risk_per_trade = types::Decimal();
    bad.allocation = D("-1");
    EXPECT_THROW(Breakout{bad}, std::invalid_argument);
}

}  // namespace
// Runs the backtests of a test with shorting allowed.
struct AllowShort {
    AllowShort() { gAllowShort = true; }
    ~AllowShort() { gAllowShort = false; }
    AllowShort(const AllowShort&) = delete;
    AllowShort& operator=(const AllowShort&) = delete;
};

BreakoutParams ShortParams() {
    auto p = Params();
    p.direction = BreakoutParams::Direction::kShort;
    return p;
}

TEST(BreakoutShort, SellsTheBreakDownAndCoversAtTheTarget) {
    AllowShort shorts;
    // Nr4's first test upside down: hour 5 breaks 11.99, hour 6 closes at
    // 9.8, past the target 9.99, and hour 7 opens at 10.
    const auto trades =
        Backtest(MirroredNr4Then({{"12.5", "14", "12.4", "13.8"},
                                  {"13.8", "15.5", "13.5", "15.2"},
                                  {"15", "15", "15", "15"}}),
                 ShortParams());
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].side, Side::kSell);
    EXPECT_EQ(trades[0].price, D("11.99"));
    EXPECT_EQ(trades[1].side, Side::kBuy);
    EXPECT_EQ(trades[1].price, D("10"));
}

TEST(BreakoutShort, AMarginCallLeavesItFlatWithNothingResting) {
    // Sold short at 11.99 with 1.15 times that locked (13.7885): the paper
    // venue calls it at the first tick past, 13.79, under the stop (14.02),
    // cancelling the stop and covering with an order the strategy never
    // placed. Hour 7 then rises through 14.02: a stop put back for the short
    // would buy there and leave it long.
    auto options = Options(9);
    options.paper.allow_short = true;
    options.paper.short_margin = D("1.15");
    auto result = backtest::RunBacktest(
        MirroredNr4Then({{"12.5", "14", "12.4", "13.8"},
                         {"13.5", "13.6", "11.1", "11.5"},
                         {"11.5", "11.6", "10", "10.2"},
                         {"10", "10", "10", "10"}}),
        std::make_unique<Breakout>(ShortParams()), options);
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 2u);
    EXPECT_EQ(result->fills[0].side, Side::kSell);
    EXPECT_EQ(result->fills[0].price, D("11.99"));
    EXPECT_EQ(result->fills[1].side, Side::kBuy);
    EXPECT_EQ(result->fills[1].price, D("13.79"));
    EXPECT_TRUE(result->positions.empty());
}

TEST(BreakoutShort, TheProtectiveStopBuysAboveTheSetup) {
    AllowShort shorts;
    const auto trades =
        Backtest(MirroredNr4Then({{"12.5", "14", "12.4", "13.8"},
                                  {"13", "13.2", "10.5", "11"},
                                  {"11", "11", "11", "11"}}),
                 ShortParams());
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[1].side, Side::kBuy);
    EXPECT_EQ(trades[1].price, D("14.02"));
}

TEST(BreakoutShort, AVenueThatCannotShortRefusesTheEntry) {
    const auto trades =
        Backtest(MirroredNr4Then({{"12.5", "14", "12.4", "13.8"},
                                  {"13.8", "15.5", "13.5", "15.2"},
                                  {"15", "15", "15", "15"}}),
                 ShortParams());
    EXPECT_TRUE(trades.empty());
}

TEST(BreakoutShort, TheTrendFilterKeepsItOutAboveTheAverage) {
    AllowShort shorts;
    auto params = ShortParams();
    params.trend_sma = 3;  // the setup bar closes at 13, the average is 13
    const auto trades =
        Backtest(MirroredNr4Then({{"12.5", "14", "12.4", "13.8"},
                                  {"13.8", "13.8", "13.8", "13.8"}}),
                 params);
    EXPECT_TRUE(trades.empty());
}

TEST(BreakoutShort, ARestingTargetBuysWhereThePriceReachesIt) {
    AllowShort shorts;
    auto params = ShortParams();
    params.resting_target = true;
    const auto trades =
        Backtest(MirroredNr4Then({{"12.5", "14", "12.4", "13.8"},
                                  {"13.8", "15.5", "13.5", "15.2"},
                                  {"15", "15", "15", "15"}}),
                 params);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[1].side, Side::kBuy);
    EXPECT_EQ(trades[1].price, D("9.99"));
}

TEST(BreakoutShort, ChandelierTrailLowersBuyStopFromLowestClose) {
    // Mirror of the long chandelier series about 25: hours 0..4 have 2-bar ATR
    // = 3, NR4 high 14 and low 12 -> short entry sell-stop at 11.99, initial
    // buy-stop at 14.02.
    auto params = ShortParams();
    params.target_multiple = D("0");
    params.atr_bars = 2;
    params.trail_bars = 4;
    params.trail_atr = D("1.5");
    Breakout strategy(params);
    FakeContext context;
    context.bars.clear();
    for (const auto& b :
         std::vector<std::array<const char*, 4>>{{"13", "15", "11", "13"},
                                                 {"13", "15", "12", "13"},
                                                 {"13", "15", "10", "13"},
                                                 {"13", "15", "11", "13"},
                                                 {"13", "14", "12", "13"}}) {
        context.Add(b);
    }
    context.venue.cancel_result = trading::CancelOutcome::kCancelled;
    Feed(strategy, context);  // order-1: sell-stop 11.99
    strategy.OnFill(context, FillOf("order-1", Side::kSell, "1", "11.99"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("14.02"));

    // Hour 5: TR = 3.1, ATR = 3.05, lowest close = 10.0; 10.0 + 4.575 = 14.575
    // -> 14.58 >= 14.02, so the stop is not raised.
    Feed(strategy, context, {"12.2", "12.2", "9.9", "10.0"});
    EXPECT_EQ(context.venue.orders.size(), 2u);

    // Hour 6: TR = 2.1, ATR = 2.575, lowest close = 8.5; 8.5 + 3.8625 =
    // 12.3625 -> rounded UP to 12.37 (strictly above close 8.5).
    Feed(strategy, context, {"10.0", "10.4", "8.3", "8.5"});
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-2"});
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[2].type, types::OrderType::kStop);
    EXPECT_EQ(context.venue.orders[2].stop_price, D("12.37"));

    // Hour 7: bounce to 11.0 with wide range (TR = 4.0, ATR = 3.2875 ->
    // candidate 13.44 > 12.37): never raises the buy-stop.
    Feed(strategy, context, {"8.6", "12.0", "8.0", "11.0"});
    EXPECT_EQ(context.venue.orders.size(), 3u);

    // Hour 8: closes at 11.65 (TR = 0.9, ATR = 2.09375 -> candidate 8.5 +
    // 3.140625 = 11.640625 -> 11.65 == bar.close): never lowers a buy-stop to
    // at or below bar.close.
    Feed(strategy, context, {"11.65", "11.9", "11.65", "11.65"});
    EXPECT_EQ(context.venue.orders.size(), 3u);

    // Hour 9: bounces higher to 11.8 on narrow range (candidate 10.26 < 11.8):
    // still <= bar.close, so still held at 12.37.
    Feed(strategy, context, {"11.7", "11.9", "11.65", "11.8"});
    EXPECT_EQ(context.venue.orders.size(), 3u);

    // End-to-end backtest: short enters at 11.99, lowers stop to 12.37 on
    // hour 6, and covers at 12.37 when hour 7 rallies through it.
    AllowShort shorts;
    const auto trades =
        Backtest(MirroredNr4Then({{"12.8", "15.1", "12.8", "15.0"},
                                  {"15.0", "16.7", "14.6", "16.5"},
                                  {"16.0", "16.5", "12.0", "12.5"}}),
                 params);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].side, Side::kSell);
    EXPECT_EQ(trades[0].price, D("11.99"));
    EXPECT_EQ(trades[1].side, Side::kBuy);
    EXPECT_EQ(trades[1].price, D("12.37"));
}

TEST(Breakout, FactoryParsesAndValidatesTrailAtr) {
    config::LoadOptions opts;
    opts.getenv = [](const std::string&) -> std::optional<std::string> {
        return std::nullopt;
    };
    opts.base_dir =
        std::filesystem::temp_directory_path() / "kestrel-no-such-dir";
    const auto make = [&](const std::string& extra) {
        const std::string toml =
            "[general]\n"
            "provider = 'kraken'\n"
            "mode = 'paper'\n"
            "symbols = ['BTC/USD']\n"
            "[strategy]\n"
            "symbol = 'BTC/USD'\n"
            "quantity = 1\n" +
            extra;
        auto cfg = config::KrakenConfiguration::Parse(toml, opts);
        EXPECT_TRUE(cfg.has_value());
        return CreateStrategy("breakout", *cfg);
    };

    auto chandelier = make("trail_bars = 22\ntrail_atr = 3\n");
    ASSERT_OK(chandelier);
    EXPECT_EQ((*chandelier)->Needs().warmup_bars, 85u);  // 6 * 14 + 1

    auto custom_atr = make("trail_bars = 22\ntrail_atr = 2.5\natr_bars = 10\n");
    ASSERT_OK(custom_atr);
    EXPECT_EQ((*custom_atr)->Needs().warmup_bars, 61u);  // 6 * 10 + 1

    auto longer_trail = make("trail_bars = 40\ntrail_atr = 3\natr_bars = 5\n");
    ASSERT_OK(longer_trail);
    EXPECT_EQ((*longer_trail)->Needs().warmup_bars, 40u);  // max(40, 31)

    auto zero_atr = make("trail_bars = 0\ntrail_atr = 0\n");
    ASSERT_OK(zero_atr);
    EXPECT_EQ((*zero_atr)->Needs().warmup_bars, 4u);

    EXPECT_FALSE(make("trail_atr = 3\n").has_value());
    EXPECT_FALSE(make("trail_bars = 0\ntrail_atr = 3\n").has_value());
    EXPECT_FALSE(make("trail_bars = 22\ntrail_atr = -1\n").has_value());
    EXPECT_FALSE(make("trail_bars = 22\ntrail_atr = 'bad'\n").has_value());
}

TEST(BreakoutShort, AFailedLongReversesOnceIntoAShort) {
    AllowShort shorts;
    auto params = Params();
    params.reverse = true;
    // Long at 13.01 in hour 5; hour 6 falls through the stop at 10.98 and
    // the short is sold there, with its stop above the NR4's high (13, and
    // 10 bps: 13.02). Hour 7 rises through that: covered, and not reversed
    // again.
    const auto trades = Backtest(Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                          {"13", "13.2", "10.5", "11"},
                                          {"11", "13.5", "11", "13.5"},
                                          {"13.5", "13.5", "13.5", "13.5"}}),
                                 params, 9);
    ASSERT_EQ(trades.size(), 4u);
    EXPECT_EQ(trades[0].side, Side::kBuy);
    EXPECT_EQ(trades[0].price, D("13.01"));
    EXPECT_EQ(trades[1].side, Side::kSell);
    EXPECT_EQ(trades[1].price, D("10.98"));
    EXPECT_EQ(trades[2].side, Side::kSell);
    EXPECT_EQ(trades[2].price, D("10.98"));
    EXPECT_EQ(trades[3].side, Side::kBuy);
    EXPECT_EQ(trades[3].price, D("13.02"));

    // Reversal sized by risk_fraction uses the post-stop balance and the stop
    // fill price (10.98 -> stop 13.02, distance 2.04): 10,000 USD at 0.02
    // risks 200 USD (98.5221 units), loses ~200 USD on the stop, then risks
    // 0.02 of ~9,800 USD = 196 USD (96.0784 units) on the reversal.
    auto rf = params;
    rf.quantity = D("200");
    rf.risk_fraction = D("0.02");
    auto rf_res =
        backtest::RunBacktest(Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                       {"13", "13.2", "10.5", "11"},
                                       {"11", "13.5", "11", "13.5"},
                                       {"13.5", "13.5", "13.5", "13.5"}}),
                              std::make_unique<Breakout>(rf), Options(9));
    ASSERT_OK(rf_res);
    ASSERT_EQ(rf_res->fills.size(), 4u);
    EXPECT_EQ(rf_res->fills[0].quantity, D("98.5221"));
    EXPECT_EQ(rf_res->fills[2].quantity, D("96.0784"));
}

TEST(BreakoutShort, AFailedShortReversesIntoALong) {
    AllowShort shorts;
    auto params = ShortParams();
    params.reverse = true;
    // Short at 11.99; hour 6 rises through its stop at 14.02 and the long is
    // bought there, its stop below the NR4's low upside down (12, less 10
    // bps: 11.98). Hour 7 falls through that.
    const auto trades =
        Backtest(MirroredNr4Then({{"12.5", "14", "12.4", "13.8"},
                                  {"13", "13.2", "10.5", "11"},
                                  {"11", "13.5", "11", "13.5"},
                                  {"13.5", "13.5", "13.5", "13.5"}}),
                 params, 9);
    ASSERT_EQ(trades.size(), 4u);
    EXPECT_EQ(trades[1].side, Side::kBuy);
    EXPECT_EQ(trades[1].price, D("14.02"));
    EXPECT_EQ(trades[2].side, Side::kBuy);
    EXPECT_EQ(trades[2].price, D("14.02"));
    EXPECT_EQ(trades[3].side, Side::kSell);
    EXPECT_EQ(trades[3].price, D("11.98"));
}

TEST(BreakoutShort, ATargetOrARaisedStopDoesNotReverse) {
    AllowShort shorts;
    auto params = Params();
    params.reverse = true;
    const auto target = Backtest(Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                          {"13.8", "15.5", "13.5", "15.2"},
                                          {"15", "15", "15", "15"}}),
                                 params);
    EXPECT_EQ(target.size(), 2u);
    // Breakeven at 1R (2.03 above the entry): hour 5 closes at 15.1, the
    // stop goes to 13.01, and hour 6 falls through it.
    params.breakeven_r = D("1");
    params.target_multiple = D("0");
    const auto raised = Backtest(Nr4Then({{"12.5", "15.1", "12.4", "15.1"},
                                          {"15", "15", "12", "12"},
                                          {"12", "12", "12", "12"}}),
                                 params);
    ASSERT_EQ(raised.size(), 2u);
    EXPECT_EQ(raised[1].price, D("13.01"));
}

TEST(BreakoutShort,
     AChandelierTrailedStopDoesNotReverseButAnUnmovedStopStillDoes) {
    AllowShort shorts;
    auto params = NoTarget();
    params.reverse = true;
    params.atr_bars = 2;
    params.trail_bars = 2;
    params.trail_atr = D("1.2");

    // 1. UpThenBack raises the stop from 10.98 to 12.4 on hour 6: hour 7's
    // drop hits 12.4 and exits flat without reversing into a short.
    const auto trailed = Backtest(UpThenBack(), params);
    ASSERT_EQ(trailed.size(), 2u);
    EXPECT_EQ(trailed[0].side, Side::kBuy);
    EXPECT_EQ(trailed[0].price, D("13.01"));
    EXPECT_EQ(trailed[1].side, Side::kSell);
    EXPECT_EQ(trailed[1].price, D("12.4"));

    // 2. When hour 5's chandelier candidate (10.8) has not raised the initial
    // stop (10.98), hour 6 hitting 10.98 still reverses into a short, and the
    // reversed short then trails its own chandelier buy-stop down to 11.38 on
    // hour 7 (TR = 4.4, ATR = 3.65, 7 + 1.2 * 3.65 = 11.38 < 13.02).
    const auto reversed = Backtest(Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                            {"13", "13.2", "10.5", "11"},
                                            {"11", "11.2", "6.8", "7.0"},
                                            {"7.5", "12.0", "7.5", "11.5"}}),
                                   params, 9);
    ASSERT_EQ(reversed.size(), 4u);
    EXPECT_EQ(reversed[0].side, Side::kBuy);
    EXPECT_EQ(reversed[0].price, D("13.01"));
    EXPECT_EQ(reversed[1].side, Side::kSell);
    EXPECT_EQ(reversed[1].price, D("10.98"));
    EXPECT_EQ(reversed[2].side, Side::kSell);
    EXPECT_EQ(reversed[2].price, D("10.98"));
    EXPECT_EQ(reversed[3].side, Side::kBuy);
    EXPECT_EQ(reversed[3].price, D("11.38"));
}

TEST(BreakoutShort, AFairValueGapShortsTheBounceAndReversesAnInversionGap) {
    AllowShort shorts;
    // Bearish FVG on hours 2..4 (mirrored about 25 from a bullish FVG: hour 2
    // low 13, hour 4 high 12, close 9.5): throwback rests a post-only sell
    // limit at 12 (the bottom of the bearish gap), with the protective stop
    // above 13 (13.02). Hour 5 bounces to 12.2 (fills at 12 as a maker), and
    // hour 6 drops to 5.8, closing at 6 (the target: 12 - 6 = 6), covered at
    // hour 7's open.
    auto short_fvg = ShortParams();
    short_fvg.setup = BreakoutParams::Setup::kFairValueGap;
    short_fvg.entry = BreakoutParams::Entry::kThrowback;
    const auto trades = Backtest(Mirrored({{"12", "14", "10", "12"},
                                           {"12", "13", "10", "12"},
                                           {"10.5", "12", "10", "11.5"},
                                           {"11.5", "15", "11", "14.5"},
                                           {"14.5", "16", "13", "15.5"},
                                           {"15.5", "15.8", "12.8", "14.5"},
                                           {"14.5", "19.2", "14.5", "19"},
                                           {"19", "19", "19", "19"}}),
                                 short_fvg);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].side, Side::kSell);
    EXPECT_EQ(trades[0].price, D("12"));
    EXPECT_EQ(trades[1].side, Side::kBuy);
    EXPECT_EQ(trades[1].price, D("6"));
    // min_gap_bps on the negated prices: the gap is 12 to 13, 1 / 12 of its
    // bottom (the mirrored top), about 833 bps.
    for (const auto& [bps, count] :
         std::vector<std::pair<const char*, std::size_t>>{{"820", 2},
                                                          {"840", 0}}) {
        auto gapped = short_fvg;
        gapped.min_gap_bps = D(bps);
        EXPECT_EQ(Backtest(Mirrored({{"12", "14", "10", "12"},
                                     {"12", "13", "10", "12"},
                                     {"10.5", "12", "10", "11.5"},
                                     {"11.5", "15", "11", "14.5"},
                                     {"14.5", "16", "13", "15.5"},
                                     {"15.5", "15.8", "12.8", "14.5"},
                                     {"14.5", "19.2", "14.5", "19"},
                                     {"19", "19", "19", "19"}}),
                           gapped)
                      .size(),
                  count)
            << bps;
    }

    // Inversion FVG (long throwback with reverse = true): hours 3..5 form a
    // gap from 14 to 15; hour 6 fills the limit buy at 15 and falls through
    // the protective stop under 14 (13.98), reversing into a short at 13.98
    // with its protective stop above the gap's top (15 + 10 bps = 15.02),
    // which hour 7 hits.
    auto inv = Throwback();
    inv.setup = BreakoutParams::Setup::kFairValueGap;
    inv.reverse = true;
    const auto reversed = Backtest(Nr4Then({{"12.5", "17", "15", "16.5"},
                                            {"16", "16.2", "13.5", "13.8"},
                                            {"13.8", "15.5", "13.8", "15.2"},
                                            {"15.2", "15.2", "15.2", "15.2"}}),
                                   inv, 9);
    ASSERT_EQ(reversed.size(), 4u);
    EXPECT_EQ(reversed[0].side, Side::kBuy);
    EXPECT_EQ(reversed[0].price, D("15"));
    EXPECT_EQ(reversed[1].side, Side::kSell);
    EXPECT_EQ(reversed[1].price, D("13.98"));
    EXPECT_EQ(reversed[2].side, Side::kSell);
    EXPECT_EQ(reversed[2].price, D("13.98"));
    EXPECT_EQ(reversed[3].side, Side::kBuy);
    EXPECT_EQ(reversed[3].price, D("15.02"));
}

TEST(Breakout, GappedEntryBuyStopPartiallyFillsAndProtectsFilledLots) {
    // Direct PaperTradingVenue + Breakout check: 14 USD reserves the 1.0 BTC
    // entry stop at 13.01, then an open gap to 15.00 partially fills 0.9333
    // BTC (13.9995 USD) and cancels the unfillable remainder with
    // "insufficient funds at fill time", arming a protective stop for 0.9333.
    {
        auto data = Nr4Then({});
        trading::PaperOptions paper;
        paper.initial_balances = {{"USD", D("14")}};
        paper.slippage = D("0");
        paper.maker_fee_rate = D("0");
        paper.taker_fee_rate = D("0");
        auto venue = std::make_shared<trading::PaperTradingVenue>(data, paper);

        Breakout strategy(Params());
        struct PaperContext : FakeContext {
            explicit PaperContext(
                std::shared_ptr<trading::PaperTradingVenue> v)
                : paper(std::move(v)) {}
            trading::TradingVenue& Venue() override { return *paper; }
            std::shared_ptr<trading::PaperTradingVenue> paper;
        } pctx(venue);

        std::vector<trading::ExecutionUpdate> updates;
        auto sub = venue->StreamExecutions(
            [&](const trading::ExecutionUpdate& u) {
                if (u.fill || u.order) {
                    updates.push_back(u);
                }
                if (u.fill) {
                    strategy.OnFill(pctx, *u.fill);
                }
                if (u.order) {
                    strategy.OnOrderUpdate(pctx, *u.order);
                }
            });
        ASSERT_OK(sub);

        types::Quote before;
        before.symbol = kSymbol;
        before.bid = before.ask = D("12");
        venue->OnQuote(before);

        Feed(strategy, pctx);

        auto open_before = venue->GetOpenOrders();
        ASSERT_OK(open_before);
        ASSERT_EQ(open_before->size(), 1u);
        const std::string entry_id = (*open_before)[0].order_id;
        EXPECT_EQ((*open_before)[0].quantity, D("1"));
        EXPECT_EQ((*open_before)[0].stop_price, D("13.01"));

        types::Quote gap;
        gap.symbol = kSymbol;
        gap.bid = gap.ask = D("15");
        venue->OnQuote(gap);

        ASSERT_EQ(updates.size(), 2u);
        ASSERT_TRUE(updates[0].fill.has_value());
        EXPECT_EQ(updates[0].fill->quantity, D("0.9333"));
        EXPECT_EQ(updates[0].fill->price, D("15"));
        ASSERT_TRUE(updates[0].order.has_value());
        EXPECT_EQ(updates[0].order->state, types::OrderState::kPartiallyFilled);

        EXPECT_FALSE(updates[1].fill.has_value());
        ASSERT_TRUE(updates[1].order.has_value());
        EXPECT_EQ(updates[1].order->order_id, entry_id);
        EXPECT_EQ(updates[1].order->state, types::OrderState::kCancelled);
        EXPECT_EQ(updates[1].order->filled_quantity, D("0.9333"));
        EXPECT_EQ(updates[1].order->reason, "insufficient funds at fill time");

        auto open_after = venue->GetOpenOrders();
        ASSERT_OK(open_after);
        ASSERT_EQ(open_after->size(), 1u);
        EXPECT_EQ((*open_after)[0].side, Side::kSell);
        EXPECT_EQ((*open_after)[0].type, types::OrderType::kStop);
        EXPECT_EQ((*open_after)[0].quantity, D("0.9333"));
        EXPECT_EQ((*open_after)[0].stop_price, D("10.98"));
    }

    // End-to-end RunBacktest check: hour 5 gaps to 15 (buying 0.9333 BTC) and
    // hour 6 drops through the 10.98 protective stop, exiting all 0.9333 BTC.
    auto data = Nr4Then({{"15", "15.5", "14.5", "15"},
                         {"13", "13.2", "10.5", "11"},
                         {"11", "11", "11", "11"}});
    auto opts = Options(8);
    opts.paper.initial_balances = {{"USD", D("14")}};
    auto res = backtest::RunBacktest(
        data, std::make_unique<Breakout>(Params()), opts);
    ASSERT_OK(res);
    ASSERT_EQ(res->fills.size(), 2u);
    EXPECT_EQ(res->fills[0].side, Side::kBuy);
    EXPECT_EQ(res->fills[0].price, D("15"));
    EXPECT_EQ(res->fills[0].quantity, D("0.9333"));
    EXPECT_EQ(res->fills[1].side, Side::kSell);
    EXPECT_EQ(res->fills[1].price, D("10.98"));
    EXPECT_EQ(res->fills[1].quantity, D("0.9333"));
    EXPECT_TRUE(res->positions.empty());
}

TEST(Breakout,
     UnansweredEntriesAdoptActiveOrdersAndLateFillsForLongThrowbackAndShort) {
    // 1. Long buy-stop (Arm): unanswered kTimeout sets BusyWithOrders(), avoids
    // CancelOrder("") if arm_bars elapses first, cancels immediately when
    // adopted after expiry, or enters + places protective stop on fill.
    {
        std::vector<std::string> errors;
        FakeContext ctx;
        ctx.log = LogContext(
            "breakout", [&](LogContext::Level lvl, std::string_view line) {
                if (lvl == LogContext::Level::kError) {
                    errors.emplace_back(line);
                }
            });
        Breakout strategy(Params());  // arm_bars = 1
        ctx.venue.reject_category = types::ErrorCategory::kTimeout;
        Feed(strategy, ctx);
        EXPECT_TRUE(strategy.BusyWithOrders());

        // Quiet bar elapses arm_bars while mEntryId is still unknown: must NOT
        // send CancelOrder("").
        ctx.venue.reject_category.reset();
        Feed(strategy, ctx, kQuietBar);
        EXPECT_TRUE(ctx.venue.cancels.empty());
        EXPECT_TRUE(strategy.BusyWithOrders());

        // Poll finds the order active -> adopted and immediately disarmed!
        ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
        types::OrderStatus active;
        active.order_id = "late-stop-1";
        active.symbol = kSymbol;
        active.side = Side::kBuy;
        active.type = types::OrderType::kStop;
        active.quantity = D("1");
        active.state = types::OrderState::kNew;
        strategy.OnOrderUpdate(ctx, active);
        EXPECT_FALSE(strategy.BusyWithOrders());
        ASSERT_EQ(ctx.tracked_orders, std::vector<std::string>{"late-stop-1"});
        ASSERT_EQ(ctx.venue.cancels, std::vector<std::string>{"late-stop-1"});
        EXPECT_TRUE(errors.empty());
    }

    // 2. Throwback limit (ArmThrowback): unanswered kNetwork preserves mLevels,
    // clears BusyWithOrders() on grace expiry, and adopts a post-grace-expiry
    // late fill with its protective stop!
    {
        std::vector<std::string> errors;
        FakeContext ctx;
        ctx.log = LogContext(
            "breakout", [&](LogContext::Level lvl, std::string_view line) {
                if (lvl == LogContext::Level::kError) {
                    errors.emplace_back(line);
                }
            });
        auto p = Params();
        p.entry = BreakoutParams::Entry::kThrowback;
        Breakout strategy(p);
        // Watching NR4 (high 13, trigger 13.01, stop 10.98).
        Feed(strategy, ctx);

        // Confirming close above 13.01 triggers ArmThrowback -> kNetwork!
        ctx.venue.reject_category = types::ErrorCategory::kNetwork;
        Feed(strategy, ctx, {"12.5", "14", "12.5", "13.5"});
        EXPECT_TRUE(strategy.BusyWithOrders());
        ctx.venue.reject_category.reset();

        // Grace period expires unfound (empty order_id, kExpired).
        types::OrderStatus expired;
        expired.symbol = kSymbol;
        expired.side = Side::kBuy;
        expired.state = types::OrderState::kExpired;
        strategy.OnOrderUpdate(ctx, expired);
        EXPECT_FALSE(strategy.BusyWithOrders());

        // Very late throwback fill arrives after grace expiry -> adopts mLevels
        // and places protective stop at 10.98 with zero error logs!
        strategy.OnFill(ctx, FillOf("late-tb-1", Side::kBuy, "1", "13"));
        EXPECT_TRUE(errors.empty());
        ASSERT_EQ(ctx.venue.orders.size(), 1u);
        EXPECT_EQ(ctx.venue.orders[0].side, Side::kSell);
        EXPECT_EQ(ctx.venue.orders[0].type, types::OrderType::kStop);
        EXPECT_EQ(ctx.venue.orders[0].quantity, D("1"));
        EXPECT_EQ(ctx.venue.orders[0].stop_price, D("10.98"));
    }

    // 3. Short market entry (direction = kShort, confirm = kCloses): unanswered
    // kTimeout -> grace expiry -> late short fill adopts short position and
    // places protective BUY stop above the setup!
    {
        std::vector<std::string> errors;
        FakeContext ctx;
        ctx.bars.clear();
        const types::Decimal about = D("25");
        for (const auto& b : std::vector<std::array<const char*, 4>>{
                 {"12", "14", "10", "12"},
                 {"12", "13", "10", "12"},
                 {"12", "15", "10", "12"},
                 {"12", "14", "10", "12"},
                 {"12", "13", "11", "12"}}) {
            types::Bar bar;
            bar.open_time = Hour(static_cast<int>(ctx.bars.size()));
            bar.open = about - D(b[0]);
            bar.high = about - D(b[2]);
            bar.low = about - D(b[1]);
            bar.close = about - D(b[3]);
            ctx.bars.push_back(bar);
        }
        ctx.log = LogContext(
            "breakout", [&](LogContext::Level lvl, std::string_view line) {
                if (lvl == LogContext::Level::kError) {
                    errors.emplace_back(line);
                }
            });

        auto sp = Params();
        sp.direction = BreakoutParams::Direction::kShort;
        sp.confirm = BreakoutParams::Confirm::kCloses;
        sp.confirm_closes = 1;
        Breakout strategy(sp);
        Feed(strategy, ctx);  // watching short NR4 (trigger 11.99, stop 14.02)

        // Close below 11.99 triggers EnterAtMarket (sell) -> kTimeout!
        ctx.venue.reject_category = types::ErrorCategory::kTimeout;
        types::Bar breakdown;
        breakdown.open_time = Hour(5);
        breakdown.open = D("12.5");
        breakdown.high = D("12.5");
        breakdown.low = D("11");
        breakdown.close = D("11.5");
        ctx.bars.push_back(breakdown);
        strategy.OnBar(ctx, kSymbol, Timeframe::kH1, breakdown);
        EXPECT_TRUE(strategy.BusyWithOrders());
        ctx.venue.reject_category.reset();

        types::OrderStatus expired;
        expired.symbol = kSymbol;
        expired.side = Side::kSell;
        expired.state = types::OrderState::kExpired;
        strategy.OnOrderUpdate(ctx, expired);
        EXPECT_FALSE(strategy.BusyWithOrders());

        // Late short fill arrives -> adopts short (-1) and places buy-stop at
        // 14.02!
        strategy.OnFill(ctx, FillOf("late-short-1", Side::kSell, "1", "11.5"));
        EXPECT_TRUE(errors.empty());
        const auto held = strategy.HeldPositions();
        ASSERT_TRUE(held.has_value());
        EXPECT_EQ(held->at(kSymbol), D("-1"));
        ASSERT_EQ(ctx.venue.orders.size(), 1u);
        EXPECT_EQ(ctx.venue.orders[0].side, Side::kBuy);
        EXPECT_EQ(ctx.venue.orders[0].type, types::OrderType::kStop);
        EXPECT_EQ(ctx.venue.orders[0].quantity, D("1"));
        EXPECT_EQ(ctx.venue.orders[0].stop_price, D("14.02"));
    }

    // 4. Reversal (reverse = true): unanswered short reversal market entry
    // preserves mShort/mReversal across grace expiry and adopts late fill!
    {
        std::vector<std::string> errors;
        FakeContext ctx;
        ctx.log = LogContext(
            "breakout", [&](LogContext::Level lvl, std::string_view line) {
                if (lvl == LogContext::Level::kError) {
                    errors.emplace_back(line);
                }
            });
        auto rp = Params();
        rp.reverse = true;
        Breakout strategy(rp);
        Feed(strategy, ctx);  // arms order-1 (buy-stop @ 13.01, stop 10.98)
        strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
        // order-2 is the protective sell-stop @ 10.98. When it fills, Reverse
        // places a short market sell -> make that unanswered!
        ctx.venue.reject_category = types::ErrorCategory::kTimeout;
        strategy.OnFill(ctx, FillOf("order-2", Side::kSell, "1", "10.98"));
        EXPECT_TRUE(strategy.BusyWithOrders());
        ctx.venue.reject_category.reset();

        types::OrderStatus expired;
        expired.symbol = kSymbol;
        expired.side = Side::kSell;
        expired.state = types::OrderState::kExpired;
        strategy.OnOrderUpdate(ctx, expired);
        EXPECT_FALSE(strategy.BusyWithOrders());

        // Late fill of the reversal short arrives -> adopts short with stop
        // above failed.high (13 + 10 bps = 13.02)!
        strategy.OnFill(ctx, FillOf("late-rev-1", Side::kSell, "1", "10.98"));
        EXPECT_TRUE(errors.empty());
        ASSERT_EQ(ctx.venue.orders.size(), 3u);
        EXPECT_EQ(ctx.venue.orders[2].side, Side::kBuy);
        EXPECT_EQ(ctx.venue.orders[2].type, types::OrderType::kStop);
        EXPECT_EQ(ctx.venue.orders[2].stop_price, D("13.02"));
    }

    // 5. Partial fill on mUnansweredEntry after OnSessionClosing sets
    // mDisarmOnAdopt: disarms the resting remainder and protects (or flattens
    // when flatten_at_close = true); and a partial fill with empty order_id
    // retains mUnansweredEntry + mDisarmOnAdopt until OnOrderUpdate arrives!
    for (const bool flatten : {false, true}) {
        FakeContext ctx;
        auto p = Params();
        p.flatten_at_close = flatten;
        Breakout strategy(p);
        ctx.venue.reject_category = types::ErrorCategory::kTimeout;
        Feed(strategy, ctx);  // Arm buy-stop 1 @ 13.01 -> unanswered!
        ctx.venue.reject_category.reset();
        ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;

        strategy.OnSessionClosing(ctx, Hour(8));  // sets mDisarmOnAdopt = true
        EXPECT_TRUE(ctx.venue.cancels.empty());

        // Partial fill (0.4 of 1.0) arrives BEFORE OnOrderUpdate.
        strategy.OnFill(ctx, FillOf("entry-44", Side::kBuy, "0.4", "13.01"));
        if (!flatten) {
            ASSERT_EQ(ctx.venue.cancels, std::vector<std::string>{"entry-44"});
            ASSERT_EQ(ctx.venue.orders.size(), 1u);
            EXPECT_EQ(ctx.venue.orders[0].type, types::OrderType::kStop);
            EXPECT_EQ(ctx.venue.orders[0].side, Side::kSell);
            EXPECT_EQ(ctx.venue.orders[0].quantity, D("0.4"));
            EXPECT_EQ(ctx.venue.orders[0].stop_price, D("10.98"));
        } else {
            // Direct market flatten without placing and cancelling a stop.
            ASSERT_EQ(ctx.venue.cancels, std::vector<std::string>{"entry-44"});
            ASSERT_EQ(ctx.venue.orders.size(), 1u);
            EXPECT_EQ(ctx.venue.orders[0].type, types::OrderType::kMarket);
            EXPECT_EQ(ctx.venue.orders[0].side, Side::kSell);
            EXPECT_EQ(ctx.venue.orders[0].quantity, D("0.4"));
        }
    }
    {
        FakeContext ctx;
        Breakout strategy(Params());
        ctx.venue.reject_category = types::ErrorCategory::kTimeout;
        Feed(strategy, ctx);
        ctx.venue.reject_category.reset();
        ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
        strategy.OnSessionClosing(ctx, Hour(8));

        // Partial fill with empty order_id keeps mUnansweredEntry and
        // mDisarmOnAdopt intact until OnOrderUpdate delivers order_id!
        strategy.OnFill(ctx, FillOf("", Side::kBuy, "0.4", "13.01"));
        EXPECT_TRUE(ctx.venue.cancels.empty());
        EXPECT_TRUE(ctx.venue.orders.empty());

        types::OrderStatus part;
        part.order_id = "entry-45";
        part.symbol = kSymbol;
        part.side = Side::kBuy;
        part.type = types::OrderType::kStop;
        part.quantity = D("1");
        part.filled_quantity = D("0.4");
        part.state = types::OrderState::kPartiallyFilled;
        strategy.OnOrderUpdate(ctx, part);

        ASSERT_EQ(ctx.venue.cancels, std::vector<std::string>{"entry-45"});
        ASSERT_EQ(ctx.venue.orders.size(), 1u);
        EXPECT_EQ(ctx.venue.orders[0].type, types::OrderType::kStop);
        EXPECT_EQ(ctx.venue.orders[0].quantity, D("0.4"));
    }
}

namespace {

// A regular 09:30 to 16:00 UTC session every day, for 30-minute intraday
// close-bar tests (15:30..16:00 closes right as the market closes).
class EquitySession : public types::TradingCalendar {
   public:
    std::optional<types::TradingDay> On(
        std::chrono::year_month_day date) const override {
        const types::Timestamp day{std::chrono::sys_days{date}};
        const auto open = day + std::chrono::minutes(9 * 60 + 30);
        const auto close = day + std::chrono::minutes(16 * 60);
        return types::TradingDay{open, open, close, close};
    }
    std::chrono::year_month_day DateAt(types::Timestamp t) const override {
        return std::chrono::year_month_day{
            std::chrono::floor<std::chrono::days>(t)};
    }
};

types::Timestamp HalfHour(int day, int hour, int minute) {
    return Day(day) + std::chrono::minutes(hour * 60 + minute);
}

// Builds a 30m ReplayDataSource on EquitySession: day 0 has 13 bars
// (09:30..15:30). Slots 0..5 (09:30..12:00) are wide quiet bars, slots 6..10
// (12:30..14:30) form the NR4 setup (mirrored when `mirrored` is true) arming
// at 15:00, slot 11 (15:00..15:30) is `entry_bar`, slot 12 (15:30..16:00) is
// `close_bar` (closing at 16:00 with !MarketOpen()), and day 1's 09:30 and
// 10:00 bars are `next_open_bar`.
std::shared_ptr<ReplayDataSource> HalfHourCloseBars(
    std::array<const char*, 4> entry_bar, std::array<const char*, 4> close_bar,
    std::array<const char*, 4> next_open_bar, bool mirrored = false) {
    auto data = std::make_shared<ReplayDataSource>();
    std::vector<types::Bar> series;
    const types::Decimal about = D("25");
    const auto push = [&](types::Timestamp t, std::array<const char*, 4> b) {
        types::Bar bar;
        bar.open_time = t;
        if (!mirrored) {
            bar.open = D(b[0]);
            bar.high = D(b[1]);
            bar.low = D(b[2]);
            bar.close = D(b[3]);
        } else {
            bar.open = about - D(b[0]);
            bar.high = about - D(b[2]);
            bar.low = about - D(b[1]);
            bar.close = about - D(b[3]);
        }
        series.push_back(bar);
    };
    // 09:30..12:00 (slots 0..5): wide quiet bars.
    for (int s = 0; s < 6; ++s) {
        push(HalfHour(0, 9, 30) + std::chrono::minutes(30 * s),
             {"12", "16", "8", "12"});
    }
    // 12:30..14:30 (slots 6..10): Nr4Then's 5 bars (slot 10 at 14:30..15:00
    // closes at 15:00 and arms trigger 13.01, stop 10.98, height 2; mirrored:
    // trigger 11.99, stop 14.02, height 2).
    const std::array<std::array<const char*, 4>, 5> setup = {{
        {"12", "14", "10", "12"},
        {"12", "13", "10", "12"},
        {"12", "15", "10", "12"},
        {"12", "14", "10", "12"},
        {"12", "13", "11", "12"},
    }};
    for (int k = 0; k < 5; ++k) {
        push(HalfHour(0, 12, 30) + std::chrono::minutes(30 * k), setup[k]);
    }
    // 15:00..15:30: entry_bar; 15:30..16:00: close_bar.
    push(HalfHour(0, 15, 0), entry_bar);
    push(HalfHour(0, 15, 30), close_bar);
    // Day 1 09:30..10:00 and 10:00..10:30.
    push(HalfHour(1, 9, 30), next_open_bar);
    push(HalfHour(1, 10, 0), next_open_bar);
    data->AddBars(kSymbol, Timeframe::kM30, std::move(series));
    data->SetSymbolInfo({kSymbol, D("0.01"), D("0.0001"), D("0.0001"), {}});
    data->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<EquitySession>(), false));
    return data;
}

}  // namespace

TEST(Breakout, ACloseBarTargetSellsAtTheNextOpen) {
    // Long 30m target hit on 15:30..16:00 bar (closing at 16:00): day 1
    // opens at 14.2 (below target 15.01, above stop 10.98) and sells at 09:30
    // OnSessionOpen rather than forgetting the due exit.
    auto p = Params();
    p.timeframe = Timeframe::kM30;
    auto opts = Options(0);
    opts.start = HalfHour(0, 14, 30);
    opts.end = HalfHour(1, 11, 0);
    auto data = HalfHourCloseBars({"12.5", "14", "12.4", "13.8"},
                                  {"13.8", "15.5", "13.5", "15.2"},
                                  {"14.2", "14.3", "14", "14.1"});
    auto res = backtest::RunBacktest(
        data, std::make_unique<Breakout>(p), opts);
    ASSERT_OK(res);
    ASSERT_EQ(res->fills.size(), 2u);
    EXPECT_EQ(res->fills[0].side, Side::kBuy);
    EXPECT_EQ(res->fills[0].price, D("13.01"));
    EXPECT_EQ(res->fills[1].side, Side::kSell);
    EXPECT_EQ(res->fills[1].time, HalfHour(1, 9, 30));
    EXPECT_EQ(res->fills[1].price, D("14.2"));
    EXPECT_TRUE(res->positions.empty());
}

TEST(Breakout, ACloseBarTimeExitSellsAtTheNextOpen) {
    // Long 30m max_hold_bars = 1 hit on 15:30..16:00 bar: protective stop
    // rests overnight and OnSessionOpen sells at 09:30 (not 10:00).
    auto p = Params();
    p.timeframe = Timeframe::kM30;
    p.target_multiple = D("0");
    p.max_hold_bars = 1;
    auto opts = Options(0);
    opts.start = HalfHour(0, 14, 30);
    opts.end = HalfHour(1, 11, 0);
    auto data = HalfHourCloseBars({"12.5", "14", "12.4", "13.8"},
                                  {"13.8", "14", "13.5", "13.9"},
                                  {"13.7", "13.8", "13.6", "13.7"});
    auto res = backtest::RunBacktest(
        data, std::make_unique<Breakout>(p), opts);
    ASSERT_OK(res);
    ASSERT_EQ(res->fills.size(), 2u);
    EXPECT_EQ(res->fills[1].side, Side::kSell);
    EXPECT_EQ(res->fills[1].time, HalfHour(1, 9, 30));
    EXPECT_EQ(res->fills[1].price, D("13.7"));
    EXPECT_TRUE(res->positions.empty());
}

TEST(Breakout, AnOpenGappingThroughTheStopSellsOnlyOnce) {
    // Overnight gap below the resting stop (10.98) at 09:30 open after the
    // 15:30..16:00 bar hit the target: the resting stop fills at 10.5 and
    // OnSessionOpen does not send a duplicate market sell.
    auto p = Params();
    p.timeframe = Timeframe::kM30;
    auto opts = Options(0);
    opts.start = HalfHour(0, 14, 30);
    opts.end = HalfHour(1, 11, 0);
    auto data = HalfHourCloseBars({"12.5", "14", "12.4", "13.8"},
                                  {"13.8", "15.5", "13.5", "15.2"},
                                  {"10.5", "11.5", "10.4", "11.2"});
    auto res = backtest::RunBacktest(
        data, std::make_unique<Breakout>(p), opts);
    ASSERT_OK(res);
    ASSERT_EQ(res->fills.size(), 2u);
    EXPECT_EQ(res->fills[1].side, Side::kSell);
    EXPECT_EQ(res->fills[1].time, HalfHour(1, 9, 30));
    EXPECT_EQ(res->fills[1].price, D("10.5"));
    EXPECT_TRUE(res->positions.empty());
}

TEST(Breakout, AStopFilledBeforeTheOpenLeavesNothingDue) {
    // Verify FakeContext ordering when OnFill of the resting stop arrives
    // strictly before OnSessionOpen (GoFlat clears mExitDue -> no second sell).
    FakeContext ctx;
    Breakout strategy(Params());
    Feed(strategy, ctx);  // arms order-1
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(ctx.venue.orders.size(), 2u);  // stop order-2 rests

    ctx.open = false;
    Feed(strategy, ctx, {"13.8", "15.5", "13.5", "15.2"});  // close target
    EXPECT_TRUE(ctx.venue.cancels.empty());  // stop preserved overnight
    EXPECT_EQ(ctx.venue.orders.size(), 2u);

    // Stop fills before OnSessionOpen runs.
    strategy.OnFill(ctx, FillOf("order-2", Side::kSell, "1", "10.5"));
    ctx.open = true;
    strategy.OnSessionOpen(ctx);
    EXPECT_EQ(ctx.venue.orders.size(), 2u);  // no duplicate exit!
}

TEST(Breakout, AShortsCloseBarTargetCoversAtTheNextOpen) {
    // Short 30m close-bar target hit (9.8 <= 9.99 at 16:00) -> covered at
    // 09:30 OnSessionOpen even when day 1 opens above target (10.8), plus
    // short overnight gap-up through buy-stop (14.5 > 14.02) without duplicate.
    AllowShort shorts;
    auto sp = ShortParams();
    sp.timeframe = Timeframe::kM30;
    auto opts = Options(0);
    opts.paper.allow_short = true;
    opts.start = HalfHour(0, 14, 30);
    opts.end = HalfHour(1, 11, 0);

    // Mirrored {"14.2", ...} -> 25 - 14.2 = 10.8 (> target 9.99, < 14.02).
    auto cover_open = HalfHourCloseBars({"12.5", "14", "12.4", "13.8"},
                                        {"13.8", "15.5", "13.5", "15.2"},
                                        {"14.2", "14.3", "14", "14.1"},
                                        /*mirrored=*/true);
    auto res = backtest::RunBacktest(
        cover_open, std::make_unique<Breakout>(sp), opts);
    ASSERT_OK(res);
    ASSERT_EQ(res->fills.size(), 2u);
    EXPECT_EQ(res->fills[0].side, Side::kSell);
    EXPECT_EQ(res->fills[0].price, D("11.99"));
    EXPECT_EQ(res->fills[1].side, Side::kBuy);
    EXPECT_EQ(res->fills[1].time, HalfHour(1, 9, 30));
    EXPECT_EQ(res->fills[1].price, D("10.8"));
    EXPECT_TRUE(res->positions.empty());

    // Mirrored {"10.5", ...} -> open at 25 - 10.5 = 14.5 (> stop 14.02).
    auto gap_stop = HalfHourCloseBars({"12.5", "14", "12.4", "13.8"},
                                      {"13.8", "15.5", "13.5", "15.2"},
                                      {"10.5", "11.5", "10.4", "11.2"},
                                      /*mirrored=*/true);
    auto gapped = backtest::RunBacktest(
        gap_stop, std::make_unique<Breakout>(sp), opts);
    ASSERT_OK(gapped);
    ASSERT_EQ(gapped->fills.size(), 2u);
    EXPECT_EQ(gapped->fills[1].side, Side::kBuy);
    EXPECT_EQ(gapped->fills[1].time, HalfHour(1, 9, 30));
    EXPECT_EQ(gapped->fills[1].price, D("14.5"));
    EXPECT_TRUE(gapped->positions.empty());
}

namespace {

// flatten_at_close, entering at market on the first close past the trigger.
BreakoutParams FlattenOnCloses(BreakoutParams::Direction dir) {
    auto p = FlattenAtClose();
    p.direction = dir;
    p.confirm = BreakoutParams::Confirm::kCloses;
    p.confirm_closes = 1;
    return p;
}

}  // namespace


TEST(Breakout, FlattenAtCloseCancelsAMarketEntryStillOut) {
    // kEntering at OnSessionClosing: cancel succeeds unfilled -> flat.
    FakeContext ctx;
    Breakout strategy(FlattenOnCloses(BreakoutParams::Direction::kLong));
    Feed(strategy, ctx);  // watching
    Feed(strategy, ctx, {"12.5", "14", "12.4", "13.5"});  // EnterAtMarket
    ASSERT_EQ(ctx.venue.orders.size(), 1u);
    EXPECT_EQ(ctx.venue.orders[0].type, types::OrderType::kMarket);

    ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
    strategy.OnSessionClosing(ctx, Hour(6));
    EXPECT_EQ(ctx.venue.cancels, std::vector<std::string>{"order-1"});
    EXPECT_FALSE(strategy.BusyWithOrders());
    EXPECT_EQ(ctx.venue.orders.size(), 1u);
}

TEST(Breakout, FlattenAtCloseSellsAnEntryFillingBeforeTheClose) {
    // kEntering at OnSessionClosing (both long and short): the cancel fails
    // and the entry fills while MarketOpen() -> immediately flattens at
    // market.
    for (const bool is_short : {false, true}) {
        FakeContext ctx;
        if (is_short) {
            ShortSetup(ctx);
        }
        Breakout strategy(FlattenOnCloses(is_short
                                          ? BreakoutParams::Direction::kShort
                                          : BreakoutParams::Direction::kLong));
        Feed(strategy, ctx);
        if (!is_short) {
            Feed(strategy, ctx, {"12.5", "14", "12.4", "13.5"});
        } else {
            Feed(strategy, ctx, {"12.5", "12.6", "11", "11.5"});
        }
        ASSERT_EQ(ctx.venue.orders.size(), 1u);

        // Cancel fails on the market entry; OnSessionClosing latches flatten.
        ctx.venue.cancel_error = types::ErrorCategory::kRejected;
        strategy.OnSessionClosing(ctx, Hour(6));
        EXPECT_EQ(ctx.venue.cancels, std::vector<std::string>{"order-1"});
        ctx.venue.cancel_error.reset();
        ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;

        strategy.OnFill(
            ctx, FillOf("order-1", is_short ? Side::kSell : Side::kBuy, "1",
                        is_short ? "11.5" : "13.5"));
        // order-1 (entry), order-2 (direct market flatten, no redundant stop).
        ASSERT_EQ(ctx.venue.orders.size(), 2u);
        EXPECT_EQ(ctx.venue.cancels, std::vector<std::string>{"order-1"});
        EXPECT_EQ(ctx.venue.orders[1].type, types::OrderType::kMarket);
        EXPECT_EQ(ctx.venue.orders[1].side,
                  is_short ? Side::kBuy : Side::kSell);
        EXPECT_EQ(ctx.venue.orders[1].quantity, D("1"));

        strategy.OnFill(
            ctx, FillOf("order-2", is_short ? Side::kBuy : Side::kSell, "1",
                        is_short ? "11.4" : "13.6"));
        EXPECT_FALSE(strategy.BusyWithOrders());
        EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
    }
}

TEST(Breakout, FlattenAtCloseSellsAnEntryFillingAfterTheCloseAtTheOpen) {
    // kEntering fills after 16:00 (!MarketOpen()): no order can be placed
    // while closed, the stop included, so it is sold at 09:30 OnSessionOpen.
    FakeContext ctx;
    Breakout strategy(FlattenOnCloses(BreakoutParams::Direction::kLong));
    Feed(strategy, ctx);
    Feed(strategy, ctx, {"12.5", "14", "12.4", "13.5"});  // order-1
    ctx.venue.cancel_result = trading::CancelOutcome::kAlreadyFilled;
    strategy.OnSessionClosing(ctx, Hour(6));
    EXPECT_EQ(ctx.venue.cancels, std::vector<std::string>{"order-1"});

    ctx.open = false;
    ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.5"));
    EXPECT_EQ(ctx.venue.orders.size(), 1u);
    EXPECT_EQ(ctx.venue.cancels, std::vector<std::string>{"order-1"});

    ctx.open = true;
    strategy.OnSessionOpen(ctx);
    EXPECT_EQ(ctx.venue.cancels, std::vector<std::string>{"order-1"});
    ASSERT_EQ(ctx.venue.orders.size(), 2u);
    EXPECT_EQ(ctx.venue.orders[1].type, types::OrderType::kMarket);
    EXPECT_EQ(ctx.venue.orders[1].side, Side::kSell);
}

TEST(Breakout, AStopRefusedAtTheOpenSells) {
    // The entry fills after the close, when no stop can be placed; at the
    // open the stop is refused (the price gapped through it), so it sells.
    FakeContext ctx;
    Breakout strategy(Params());
    Feed(strategy, ctx);  // arms order-1
    ctx.open = false;
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
    EXPECT_EQ(ctx.venue.orders.size(), 1u);

    ctx.open = true;
    ctx.venue.reject_type = types::OrderType::kStop;
    strategy.OnSessionOpen(ctx);
    ASSERT_EQ(ctx.venue.orders.size(), 2u);
    EXPECT_EQ(ctx.venue.orders[1].type, types::OrderType::kMarket);
    EXPECT_EQ(ctx.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(ctx.venue.orders[1].quantity, D("1"));
}

TEST(Breakout, FlattenAtCloseSellsAPartlyFilledEntryAndItsLateRestAtTheOpen) {
    // Partial fill in kEntering after OnSessionClosing + crossing fill in
    // kLong while !MarketOpen(): nothing is placed while closed, and all 1.0 is
    // sold at OnSessionOpen.
    FakeContext ctx;
    Breakout strategy(FlattenOnCloses(BreakoutParams::Direction::kLong));
    Feed(strategy, ctx);
    Feed(strategy, ctx, {"12.5", "14", "12.4", "13.5"});  // order-1
    ctx.venue.cancel_error = types::ErrorCategory::kNetwork;
    strategy.OnSessionClosing(ctx, Hour(6));
    ctx.venue.cancel_error.reset();
    ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;

    ctx.open = false;
    // 0.4 partial fill arrives while closed: Disarm cancels the remainder of
    // order-1, and the sale waits for the open.
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "0.4", "13.5"));
    EXPECT_EQ(ctx.venue.orders.size(), 1u);

    // A crossing 0.6 fill arrives while still closed: nothing more is
    // cancelled or placed.
    const auto cancels_before = ctx.venue.cancels.size();
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "0.6", "13.5"));
    EXPECT_EQ(ctx.venue.cancels.size(), cancels_before);
    EXPECT_EQ(ctx.venue.orders.size(), 1u);

    // At OnSessionOpen all 1.0 is sold.
    ctx.open = true;
    strategy.OnSessionOpen(ctx);
    ASSERT_EQ(ctx.venue.orders.size(), 2u);
    EXPECT_EQ(ctx.venue.orders[1].type, types::OrderType::kMarket);
    EXPECT_EQ(ctx.venue.orders[1].quantity, D("1"));
}

TEST(Breakout, FlattenAtCloseCancelsAnUnansweredEntryAdoptedAfterTheHook) {
    // Unanswered kEntering adopted active after OnSessionClosing ->
    // immediately cancelled.
    FakeContext ctx;
    Breakout strategy(FlattenOnCloses(BreakoutParams::Direction::kLong));
    Feed(strategy, ctx);
    ctx.venue.reject_category = types::ErrorCategory::kTimeout;
    Feed(strategy, ctx, {"12.5", "14", "12.4", "13.5"});  // unanswered!
    ctx.venue.reject_category.reset();
    EXPECT_TRUE(strategy.BusyWithOrders());

    strategy.OnSessionClosing(ctx, Hour(6));
    ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
    types::OrderStatus active;
    active.order_id = "mkt-1";
    active.symbol = kSymbol;
    active.side = Side::kBuy;
    active.type = types::OrderType::kMarket;
    active.quantity = D("1");
    active.state = types::OrderState::kNew;
    strategy.OnOrderUpdate(ctx, active);
    EXPECT_EQ(ctx.venue.cancels, std::vector<std::string>{"mkt-1"});
    EXPECT_FALSE(strategy.BusyWithOrders());
}

TEST(Breakout, FlattenAtCloseSellsAnUnansweredEntryFilledInParts) {
    // Unanswered kEntering gets OnOrderUpdate(kFilled) before OnFill (in two
    // partial fills): still remembers mFlattenTrade and flattens on fill.
    FakeContext ctx;
    Breakout strategy(FlattenOnCloses(BreakoutParams::Direction::kLong));
    Feed(strategy, ctx);
    ctx.venue.reject_category = types::ErrorCategory::kTimeout;
    Feed(strategy, ctx, {"12.5", "14", "12.4", "13.5"});
    ctx.venue.reject_category.reset();
    strategy.OnSessionClosing(ctx, Hour(6));

    types::OrderStatus filled;
    filled.order_id = "mkt-2";
    filled.symbol = kSymbol;
    filled.side = Side::kBuy;
    filled.type = types::OrderType::kMarket;
    filled.quantity = D("1");
    filled.filled_quantity = D("1");
    filled.state = types::OrderState::kFilled;
    strategy.OnOrderUpdate(ctx, filled);

    ctx.venue.cancel_error = types::ErrorCategory::kRejected;
    strategy.OnFill(ctx, FillOf("mkt-2", Side::kBuy, "0.4", "13.5"));
    ctx.venue.cancel_error.reset();
    ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
    strategy.OnFill(ctx, FillOf("mkt-2", Side::kBuy, "0.6", "13.5"));
    ASSERT_EQ(ctx.venue.orders.size(), 1u);
    EXPECT_EQ(ctx.venue.orders[0].type, types::OrderType::kMarket);
    EXPECT_EQ(ctx.venue.orders[0].side, Side::kSell);
    EXPECT_EQ(ctx.venue.orders[0].quantity, D("1"));
}

TEST(Breakout, FlattenAtCloseSellsALateEntryFill) {
    // mLateEntry (post-grace-expiry orphan, long while open & short while
    // closed): flattens immediately when open, or at OnSessionOpen when closed.
    for (const bool while_open : {true, false}) {
        FakeContext ctx;
        const bool is_short = !while_open;
        if (is_short) {
            ShortSetup(ctx);
        }
        Breakout strategy(FlattenOnCloses(is_short
                                          ? BreakoutParams::Direction::kShort
                                          : BreakoutParams::Direction::kLong));
        Feed(strategy, ctx);
        ctx.venue.reject_category = types::ErrorCategory::kTimeout;
        if (!is_short) {
            Feed(strategy, ctx, {"12.5", "14", "12.4", "13.5"});
        } else {
            Feed(strategy, ctx, {"12.5", "12.6", "11", "11.5"});
        }
        ctx.venue.reject_category.reset();

        // Unfound grace-period expiry moves unanswered entry into mLateEntry.
        types::OrderStatus expired;
        expired.symbol = kSymbol;
        expired.side = is_short ? Side::kSell : Side::kBuy;
        expired.state = types::OrderState::kExpired;
        strategy.OnOrderUpdate(ctx, expired);
        EXPECT_FALSE(strategy.BusyWithOrders());

        // Session closing hook runs while flat with mLateEntry waiting.
        strategy.OnSessionClosing(ctx, Hour(6));
        ctx.open = while_open;
        ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;

        strategy.OnFill(
            ctx, FillOf("orphan-1", is_short ? Side::kSell : Side::kBuy, "1",
                        is_short ? "11.5" : "13.5"));
        if (while_open) {
            ASSERT_EQ(ctx.venue.orders.size(), 1u);
            EXPECT_EQ(ctx.venue.orders[0].type, types::OrderType::kMarket);
            EXPECT_EQ(ctx.venue.orders[0].side, Side::kSell);
        } else {
            // Short while closed: nothing placed until the open covers it.
            EXPECT_TRUE(ctx.venue.orders.empty());
            EXPECT_TRUE(ctx.venue.cancels.empty());

            ctx.open = true;
            strategy.OnSessionOpen(ctx);
            ASSERT_EQ(ctx.venue.orders.size(), 1u);
            EXPECT_EQ(ctx.venue.orders[0].type, types::OrderType::kMarket);
            EXPECT_EQ(ctx.venue.orders[0].side, Side::kBuy);
        }
    }
}

TEST(Breakout, FlattenAtCloseRetriesAnExitClosedUnfilled) {
    // kExiting (both from an earlier target exit before OnSessionClosing,
    // and from OnSessionClosing itself) closes unfilled while MarketOpen() ->
    // immediately sends a new market flatten.
    for (const bool from_earlier_target : {true, false}) {
        FakeContext ctx;
        auto p = FlattenAtClose();
        if (from_earlier_target) {
            p.target_multiple = D("1");
        }
        Breakout strategy(p);
        Feed(strategy, ctx);  // order-1
        strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
        ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;

        if (from_earlier_target) {
            Feed(strategy, ctx, {"13", "15.5", "13", "15.2"});  // exit order-3
            ASSERT_EQ(ctx.venue.orders.size(), 3u);
            strategy.OnSessionClosing(ctx, Hour(6));  // latches mFlattenTrade
            EXPECT_EQ(ctx.venue.orders.size(), 3u);   // no duplicate while out
        } else {
            strategy.OnSessionClosing(ctx, Hour(6));  // exit order-3
            ASSERT_EQ(ctx.venue.orders.size(), 3u);
        }

        types::OrderStatus unfilled;
        unfilled.order_id = "order-3";
        unfilled.symbol = kSymbol;
        unfilled.side = Side::kSell;
        unfilled.state = types::OrderState::kExpired;
        strategy.OnOrderUpdate(ctx, unfilled);

        // Immediately re-flattens (order-4) instead of resting overnight.
        ASSERT_EQ(ctx.venue.orders.size(), 4u);
        EXPECT_EQ(ctx.venue.orders[3].type, types::OrderType::kMarket);
        EXPECT_EQ(ctx.venue.orders[3].side, Side::kSell);
        EXPECT_EQ(ctx.venue.orders[3].quantity, D("1"));
    }
}

TEST(Breakout, FlattenAtCloseSellsAtTheOpenAnExitClosedUnfilledAfterTheClose) {
    // kExiting closes unfilled after 16:00 (!MarketOpen()): nothing can be
    // placed while closed, so the sale is due at OnSessionOpen.
    FakeContext ctx;
    Breakout strategy(FlattenAtClose());
    Feed(strategy, ctx);
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
    strategy.OnSessionClosing(ctx, Hour(6));  // order-3
    ASSERT_EQ(ctx.venue.orders.size(), 3u);

    ctx.open = false;
    types::OrderStatus expired;
    expired.order_id = "order-3";
    expired.symbol = kSymbol;
    expired.side = Side::kSell;
    expired.state = types::OrderState::kExpired;
    strategy.OnOrderUpdate(ctx, expired);

    EXPECT_EQ(ctx.venue.orders.size(), 3u);

    ctx.open = true;
    strategy.OnSessionOpen(ctx);
    ASSERT_EQ(ctx.venue.orders.size(), 4u);
    EXPECT_EQ(ctx.venue.orders[3].type, types::OrderType::kMarket);
    EXPECT_EQ(ctx.venue.orders[3].side, Side::kSell);
}

TEST(Breakout, FlattenAtCloseRetriesARefusedExit) {
    // Synchronous non-rate-limit refusal (kRejected) or immediate
    // ClosedUnfilled ack on Exit("session closing"): puts protective stop back
    // without recursing, and retries on the next bar / OnSessionOpen.
    FakeContext ctx;
    Breakout strategy(FlattenAtClose());
    Feed(strategy, ctx);
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
    ctx.venue.reject_type = types::OrderType::kMarket;

    strategy.OnSessionClosing(ctx, Hour(6));
    // order-2 cancelled, market exit rejected, stop order-3 put back.
    ASSERT_EQ(ctx.venue.orders.size(), 3u);
    EXPECT_EQ(ctx.venue.orders[2].type, types::OrderType::kStop);

    ctx.venue.reject_type.reset();
    strategy.OnSessionOpen(ctx);
    ASSERT_EQ(ctx.venue.orders.size(), 4u);
    EXPECT_EQ(ctx.venue.orders[3].type, types::OrderType::kMarket);
}

TEST(Breakout, FlattenAtCloseNeverCancelsTheStopWhileClosed) {
    // Real PaperTradingVenue + SessionGatedVenue closed-market trap check:
    // while closed (>= 16:00), SessionGatedVenue allows CancelOrder but refuses
    // PlaceOrder; Breakout never cancels the resting stop while closed, and
    // flattens cleanly once the clock reaches 09:30 OnSessionOpen.
    auto data = Nr4Then({});
    auto hours = std::make_shared<types::MarketHours>(
        std::make_shared<EquitySession>(), false);
    data->SetHours(hours);

    types::Timestamp now = HalfHour(0, 15, 0);
    data->SetTime(now);
    trading::PaperOptions paper_opts;
    paper_opts.slippage = D("0");
    paper_opts.maker_fee_rate = D("0");
    paper_opts.taker_fee_rate = D("0");
    auto paper = std::make_shared<trading::PaperTradingVenue>(
        data, paper_opts, [&] { return now; });
    auto gated = std::make_shared<trading::SessionGatedVenue>(
        paper, hours, [&] { return now; });

    struct GatedContext : FakeContext {
        GatedContext(std::shared_ptr<trading::TradingVenue> v,
                     std::shared_ptr<types::MarketHours> h,
                     types::Timestamp& clock)
            : gated_venue(std::move(v)),
              market_hours(std::move(h)),
              now_ref(clock) {}
        types::Timestamp Now() const override { return now_ref; }
        trading::TradingVenue& Venue() override { return *gated_venue; }
        bool MarketOpen() const override {
            return market_hours->IsOpen(now_ref);
        }
        std::shared_ptr<trading::TradingVenue> gated_venue;
        std::shared_ptr<types::MarketHours> market_hours;
        types::Timestamp& now_ref;
    } gctx(gated, hours, now);

    types::Quote q;
    q.symbol = kSymbol;
    q.received_time = now;
    q.bid = q.ask = q.last = D("12");
    paper->OnQuote(q);

    Breakout strategy(FlattenAtClose());
    Feed(strategy, gctx);  // arms buy-stop @ 13.01

    // Trigger entry at 15:10 -> places protective stop @ 10.98.
    now = HalfHour(0, 15, 10);
    data->SetTime(now);
    q.received_time = now;
    q.bid = q.ask = q.last = D("13.5");
    paper->OnQuote(q);
    auto fills = paper->GetFills(types::Timestamp{});
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 1u);
    strategy.OnFill(gctx, (*fills)[0]);

    auto open_orders = gated->GetOpenOrders();
    ASSERT_OK(open_orders);
    ASSERT_EQ(open_orders->size(), 1u);
    const std::string stop_id = (*open_orders)[0].order_id;
    EXPECT_EQ((*open_orders)[0].type, types::OrderType::kStop);

    // Advance to 16:00 (market closed). Calling OnSessionClosing and OnBar
    // while closed MUST leave `stop_id` resting on the venue.
    now = HalfHour(0, 16, 0);
    data->SetTime(now);
    ASSERT_FALSE(gctx.MarketOpen());
    strategy.OnSessionClosing(gctx, now);
    Feed(strategy, gctx, kQuietBar);

    open_orders = gated->GetOpenOrders();
    ASSERT_OK(open_orders);
    ASSERT_EQ(open_orders->size(), 1u);
    EXPECT_EQ((*open_orders)[0].order_id, stop_id);

    // Next session opens at 09:30 -> OnSessionOpen cancels `stop_id` and
    // flattens at market.
    now = HalfHour(1, 9, 30);
    data->SetTime(now);
    q.received_time = now;
    q.bid = q.ask = q.last = D("13.6");
    paper->OnQuote(q);
    ASSERT_TRUE(gctx.MarketOpen());
    strategy.OnSessionOpen(gctx);

    open_orders = gated->GetOpenOrders();
    ASSERT_OK(open_orders);
    EXPECT_TRUE(open_orders->empty());
    auto positions = gated->GetPositions();
    ASSERT_OK(positions);
    EXPECT_TRUE(positions->empty());
}

TEST(Breakout, FlattenAtCloseDoesNotReverseAStopFilledAfterTheHook) {
    // reverse = true + flatten_at_close = true: if the stop fills after
    // OnSessionClosing (having raced Exit's cancel), Breakout goes flat and
    // does not Reverse() into a new short held overnight.
    FakeContext ctx;
    auto p = FlattenAtClose();
    p.reverse = true;
    Breakout strategy(p);
    Feed(strategy, ctx);  // order-1
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(ctx.venue.orders.size(), 2u);  // stop order-2

    ctx.venue.cancel_result = trading::CancelOutcome::kAlreadyFilled;
    strategy.OnSessionClosing(ctx, Hour(6));
    EXPECT_EQ(ctx.venue.orders.size(), 2u);  // Exit returned early

    // Stop's fill arrives during the closing window -> must not reverse.
    strategy.OnFill(ctx, FillOf("order-2", Side::kSell, "1", "10.98"));
    EXPECT_EQ(ctx.venue.orders.size(), 2u);
    EXPECT_FALSE(strategy.BusyWithOrders());
    EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));

    // Nor may a bar closing later in the closing window arm a new setup.
    Feed(strategy, ctx, {"12", "14", "10", "12"});
    Feed(strategy, ctx, {"12", "13", "10", "12"});
    Feed(strategy, ctx, {"12", "15", "10", "12"});
    Feed(strategy, ctx, {"12", "13", "11", "12"});
    EXPECT_EQ(ctx.venue.orders.size(), 2u);

    // Once the next session opens, setups arm again as normal.
    strategy.OnSessionOpen(ctx);
    Feed(strategy, ctx, {"12", "12.8", "11.2", "12"});  // inside/NR4
    EXPECT_EQ(ctx.venue.orders.size(), 3u);
}

TEST(Breakout, FlattenAtCloseCoversAReversalFilledAfterTheHook) {
    // reverse = true + flatten_at_close = true: stop filled just BEFORE
    // OnSessionClosing, placing a reversal market short (order-3, kEntering);
    // OnSessionClosing fires before order-3 fills -> when order-3 fills, it is
    // immediately covered at market.
    FakeContext ctx;
    auto p = FlattenAtClose();
    p.reverse = true;
    Breakout strategy(p);
    Feed(strategy, ctx);  // order-1
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
    strategy.OnFill(ctx, FillOf("order-2", Side::kSell, "1", "10.98"));
    // order-3 is the reversal short market entry.
    ASSERT_EQ(ctx.venue.orders.size(), 3u);
    EXPECT_EQ(ctx.venue.orders[2].side, Side::kSell);
    EXPECT_EQ(ctx.venue.orders[2].type, types::OrderType::kMarket);

    ctx.venue.cancel_result = trading::CancelOutcome::kAlreadyFilled;
    strategy.OnSessionClosing(ctx, Hour(6));
    ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;

    strategy.OnFill(ctx, FillOf("order-3", Side::kSell, "1", "10.98"));
    // order-4 is the direct market buy cover (no redundant buy-stop).
    ASSERT_EQ(ctx.venue.orders.size(), 4u);
    EXPECT_EQ(ctx.venue.orders[3].side, Side::kBuy);
    EXPECT_EQ(ctx.venue.orders[3].type, types::OrderType::kMarket);
    EXPECT_EQ(ctx.venue.orders[3].quantity, D("1"));
}

TEST(Breakout, AnAdoptedStopMovedWhileClosedMovesAtTheOpen) {
    // PlaceStop while !MarketOpen() adopts an unanswered stop whose
    // stop_price differs (mStopMoved = true) WITHOUT calling MoveStop while
    // closed; OnSessionOpen then moves (or flattens) once open.
    for (const bool flatten : {false, true}) {
        const auto p = flatten ? FlattenAtClose() : Params();
        FakeContext closed_ctx;
        Breakout closed_strat(p);
        Feed(closed_strat, closed_ctx);  // order-1 (qty 1)
        closed_strat.OnFill(closed_ctx,
                            FillOf("order-1", Side::kBuy, "0.4", "13.01"));
        closed_ctx.venue.cancel_result = trading::CancelOutcome::kAlreadyClosed;
        closed_ctx.venue.reject_category = types::ErrorCategory::kTimeout;
        Feed(closed_strat, closed_ctx, kQuietBar);  // 0.4 stop unanswered!
        closed_ctx.venue.reject_category.reset();

        closed_ctx.open = false;
        if (flatten) {
            closed_strat.OnSessionClosing(closed_ctx, Hour(6));
        }
        // Venue has a 1.0 stop at 10.50; crossing 0.6 entry fill arrives while
        // closed -> mHeld == 1.0, mStopId empty -> PlaceStop adopts stop-1050
        // (setting mStopMoved = true) and MUST not cancel it while closed.
        closed_ctx.venue.open_orders = {OpenOrder(
            "stop-1050", Side::kSell, types::OrderType::kStop, "1", "10.5")};
        closed_ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
        const auto cancels_before = closed_ctx.venue.cancels.size();
        closed_strat.OnFill(closed_ctx,
                            FillOf("order-1", Side::kBuy, "0.6", "13.01"));
        EXPECT_EQ(closed_ctx.tracked_orders,
                  std::vector<std::string>{"stop-1050"});
        EXPECT_EQ(closed_ctx.venue.cancels.size(), cancels_before);

        closed_ctx.open = true;
        closed_ctx.venue.open_orders.clear();
        closed_strat.OnSessionOpen(closed_ctx);
        EXPECT_EQ(closed_ctx.venue.cancels.back(), "stop-1050");
        if (flatten) {
            EXPECT_EQ(closed_ctx.venue.orders.back().type,
                      types::OrderType::kMarket);
        } else {
            EXPECT_EQ(closed_ctx.venue.orders.back().type,
                      types::OrderType::kStop);
            EXPECT_EQ(closed_ctx.venue.orders.back().stop_price, D("10.98"));
        }
    }
}

TEST(Breakout, FlattenAtCloseRetriesAFailedDisarm) {
    // Disarm retries: (a) kEntering whose cancel failed at OnSessionClosing
    // retries Disarm on subsequent OnBar; (b) kArmed whose cancel failed at
    // OnSessionClosing and close bar retries Disarm at OnSessionOpen.
    {
        auto p = FlattenAtClose();
        p.confirm = BreakoutParams::Confirm::kCloses;
        p.confirm_closes = 1;
        FakeContext ctx;
        Breakout entering(p);
        Feed(entering, ctx);
        Feed(entering, ctx, {"12.5", "14", "12.4", "13.5"});  // order-1
        ctx.venue.cancel_error = types::ErrorCategory::kNetwork;
        entering.OnSessionClosing(ctx, Hour(6));
        EXPECT_EQ(ctx.venue.cancels.size(), 1u);
        EXPECT_TRUE(entering.BusyWithOrders());

        // Next bar retries Disarm and cancels order-1.
        ctx.venue.cancel_error.reset();
        ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
        Feed(entering, ctx, kQuietBar);
        EXPECT_EQ(ctx.venue.cancels,
                  (std::vector<std::string>{"order-1", "order-1"}));
        EXPECT_FALSE(entering.BusyWithOrders());
    }
    {
        FakeContext ctx;
        Breakout armed(Params());
        Feed(armed, ctx);  // order-1 armed
        ctx.venue.cancel_error = types::ErrorCategory::kNetwork;
        armed.OnSessionClosing(ctx, Hour(6));
        EXPECT_EQ(ctx.venue.cancels.size(), 1u);

        // Next morning OnSessionOpen retries Disarm on the stale armed entry.
        ctx.venue.cancel_error.reset();
        ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
        armed.OnSessionOpen(ctx);
        EXPECT_EQ(ctx.venue.cancels,
                  (std::vector<std::string>{"order-1", "order-1"}));
    }
}

TEST(Breakout, AnExitFilledBesideALateEntryFillSellsTheRest) {
    // Crossing late entry fill while kExiting: 0.4 partial entry disarmed at
    // OnSessionClosing -> exits 0.4 (order-2); 0.6 crossing entry fill arrives
    // while exiting; when order-2 fills 0.4, mExitRemaining hits 0 with 0.6
    // still held -> immediately sells 0.6 when open, or at the open when
    // closed.
    for (const bool open_at_exit_fill : {true, false}) {
        FakeContext ctx;
        Breakout strategy(FlattenAtClose());
        Feed(strategy, ctx);  // order-1 (qty 1)
        strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "0.4", "13.01"));
        ctx.venue.cancel_result = trading::CancelOutcome::kCancelled;
        strategy.OnSessionClosing(ctx, Hour(6));
        // order-1 cancelled, order-2 (market sell 0.4) placed directly.
        ASSERT_EQ(ctx.venue.orders.size(), 2u);
        EXPECT_EQ(ctx.venue.orders[1].type, types::OrderType::kMarket);
        EXPECT_EQ(ctx.venue.orders[1].quantity, D("0.4"));

        // Crossing 0.6 fill of order-1 arrives while in kExiting.
        strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "0.6", "13.01"));
        ctx.open = open_at_exit_fill;

        // order-2 fills its 0.4 -> 0.6 remains held.
        strategy.OnFill(ctx, FillOf("order-2", Side::kSell, "0.4", "13"));
        if (open_at_exit_fill) {
            ASSERT_EQ(ctx.venue.orders.size(), 3u);
            EXPECT_EQ(ctx.venue.orders[2].type, types::OrderType::kMarket);
            EXPECT_EQ(ctx.venue.orders[2].side, Side::kSell);
            EXPECT_EQ(ctx.venue.orders[2].quantity, D("0.6"));
            strategy.OnFill(ctx, FillOf("order-3", Side::kSell, "0.6", "13"));
            EXPECT_FALSE(strategy.BusyWithOrders());
            EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
        } else {
            // Closed: nothing placed until the open sells the 0.6.
            EXPECT_EQ(ctx.venue.orders.size(), 2u);
            ctx.open = true;
            strategy.OnSessionOpen(ctx);
            ASSERT_EQ(ctx.venue.orders.size(), 3u);
            EXPECT_EQ(ctx.venue.orders[2].type, types::OrderType::kMarket);
            EXPECT_EQ(ctx.venue.orders[2].quantity, D("0.6"));
        }
    }
}

TEST(Breakout, ALateEntryFillKeepsItsFlattenAfterTheOpen) {
    // mLateEntry retains flatten intent even after OnSessionOpen clears
    // mClosingSession (both when expiring before and after OnSessionClosing).
    for (const bool expire_after_closing : {false, true}) {
        auto p = FlattenAtClose();
        p.confirm = BreakoutParams::Confirm::kCloses;
        p.confirm_closes = 1;
        FakeContext ctx;
        Breakout strategy(p);
        Feed(strategy, ctx);
        ctx.venue.reject_category = types::ErrorCategory::kTimeout;
        Feed(strategy, ctx, {"12.5", "14", "12.4", "13.5"});
        ctx.venue.reject_category.reset();

        types::OrderStatus expired;
        expired.symbol = kSymbol;
        expired.side = Side::kBuy;
        expired.state = types::OrderState::kExpired;
        if (!expire_after_closing) {
            strategy.OnOrderUpdate(ctx, expired);
            strategy.OnSessionClosing(ctx, Hour(6));
        } else {
            strategy.OnSessionClosing(ctx, Hour(6));
            strategy.OnOrderUpdate(ctx, expired);
        }

        // Next session opens (clearing mClosingSession), then the orphan fill
        // from yesterday's flattened session arrives -> flattens at once.
        strategy.OnSessionOpen(ctx);
        strategy.OnFill(ctx, FillOf("late-prev", Side::kBuy, "1", "13.5"));
        ASSERT_EQ(ctx.venue.orders.size(), 1u);
        EXPECT_EQ(ctx.venue.orders[0].type, types::OrderType::kMarket);
        EXPECT_EQ(ctx.venue.orders[0].side, Side::kSell);
        EXPECT_EQ(ctx.venue.orders[0].quantity, D("1"));
    }
}

TEST(Breakout, AnExitDueAfterTheTargetSoldIsSentWhenThePairCloses) {
    // OCO CancelOutcome::kAlreadyClosed in Exit followed by unfilled
    // OnOrderUpdate on both OCO legs: executes the pending mExitDue instead of
    // placing a new stop.
    auto p = FlattenAtClose();
    p.resting_target = true;
    p.target_multiple = D("1");
    FakeContext ctx;
    ctx.venue.oco = true;
    Breakout strategy(p);
    Feed(strategy, ctx);  // order-1
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
    ASSERT_EQ(ctx.venue.ocos.size(), 1u);  // limit order-2, stop order-3

    ctx.venue.cancel_result = trading::CancelOutcome::kAlreadyClosed;
    strategy.OnSessionClosing(ctx, Hour(6));
    // Exit returned waiting for OCO updates; mExitDue == "session closing".
    EXPECT_EQ(ctx.venue.orders.size(), 3u);

    types::OrderStatus closed_leg;
    closed_leg.symbol = kSymbol;
    closed_leg.side = Side::kSell;
    closed_leg.state = types::OrderState::kExpired;
    closed_leg.order_id = "order-2";
    strategy.OnOrderUpdate(ctx, closed_leg);
    closed_leg.order_id = "order-3";
    strategy.OnOrderUpdate(ctx, closed_leg);

    // Immediately sends market flatten (order-4), not a new stop.
    ASSERT_EQ(ctx.venue.orders.size(), 4u);
    EXPECT_EQ(ctx.venue.orders[3].type, types::OrderType::kMarket);
    EXPECT_EQ(ctx.venue.orders[3].side, Side::kSell);
    EXPECT_EQ(ctx.venue.orders[3].quantity, D("1"));
}

class SyncExitVenue : public kestrel::testing::RecordingVenue {
   public:
    using Hook = std::function<void(const types::OrderRequest&,
                                    const std::string&)>;
    Hook on_place;

    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override {
        auto ack = RecordingVenue::PlaceOrder(request);
        if (ack && on_place) {
            Hook hook = on_place;
            hook(request, ack->order_id);
        }
        return ack;
    }
};

class ConfigurableContext : public FakeContext {
   public:
    types::SymbolInfo symbol_info{
        kSymbol, D("0.01"), D("0.0001"), D("0.0001"), {}};
    SyncExitVenue sync_venue;

    trading::TradingVenue& Venue() override { return sync_venue; }
    types::Result<types::SymbolInfo> SymbolInfo(
        const types::Symbol&) override {
        return symbol_info;
    }
};

TEST(Breakout, SynchronousPartialExitFillUpdatesRemainingAndExitsRest) {
    ConfigurableContext ctx;
    ctx.sync_venue.cancel_result = trading::CancelOutcome::kCancelled;
    Breakout strategy(FlattenAtClose());
    Feed(strategy, ctx);  // order-1 armed
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "0.6", "13.01"));
    types::OrderStatus partial;
    partial.order_id = "order-1";
    partial.symbol = kSymbol;
    partial.side = Side::kBuy;
    partial.type = types::OrderType::kStop;
    partial.time_in_force = types::TimeInForce::kGtc;
    partial.quantity = D("1");
    partial.filled_quantity = D("0.6");
    partial.stop_price = D("13.01");
    partial.state = types::OrderState::kPartiallyFilled;
    strategy.OnOrderUpdate(ctx, partial);

    // At session close: Disarm cancels order-1, GoLong enters kLong (0.6) and
    // immediately exits at market (order-2). Inside PlaceOrder, 0.25 fills
    // synchronously before PlaceOrder returns kPartiallyFilled.
    ctx.sync_venue.ack_state = types::OrderState::kPartiallyFilled;
    ctx.sync_venue.on_place = [&](const types::OrderRequest& req,
                                  const std::string& id) {
        if (req.type == types::OrderType::kMarket && req.side == Side::kSell) {
            ctx.sync_venue.on_place = nullptr;
            strategy.OnFill(ctx, FillOf(id.c_str(), Side::kSell, "0.25", "13"));
        }
    };
    strategy.OnSessionClosing(ctx, Hour(6));
    ctx.sync_venue.ack_state = types::OrderState::kNew;
    ASSERT_EQ(ctx.sync_venue.orders.size(), 2u);
    EXPECT_EQ(ctx.sync_venue.orders[1].quantity, D("0.6"));
    EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0.35"));
    EXPECT_TRUE(strategy.BusyWithOrders());

    // A crossing late buy fill (0.4) arrives while order-2 still has 0.35
    // left to fill.
    strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "0.4", "13.01"));
    EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0.75"));

    // When order-2 finishes its remaining 0.35, mExitRemaining reaches 0 (not
    // stuck at 0.25) and Breakout immediately sells the uncovered 0.4.
    strategy.OnFill(ctx, FillOf("order-2", Side::kSell, "0.35", "13"));
    ASSERT_EQ(ctx.sync_venue.orders.size(), 3u);
    EXPECT_EQ(ctx.sync_venue.orders[2].type, types::OrderType::kMarket);
    EXPECT_EQ(ctx.sync_venue.orders[2].side, Side::kSell);
    EXPECT_EQ(ctx.sync_venue.orders[2].quantity, D("0.4"));

    strategy.OnFill(ctx, FillOf("order-3", Side::kSell, "0.4", "13"));
    EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
    EXPECT_FALSE(strategy.BusyWithOrders());
}

TEST(Breakout, SynchronousFullExitFillInsidePlaceOrderSettlesCleanly) {
    // Full synchronous fill inside PlaceOrder logs "the exit", leaves the
    // strategy flat, and lets the next setup arm.
    {
        std::vector<std::string> lines;
        ConfigurableContext ctx;
        ctx.log = LogContext(
            "breakout", [&](LogContext::Level level, std::string_view line) {
                if (level == LogContext::Level::kInfo) {
                    lines.emplace_back(line);
                }
            });
        ctx.sync_venue.cancel_result = trading::CancelOutcome::kCancelled;
        Breakout strategy(Params());
        Feed(strategy, ctx);  // order-1
        strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
        ASSERT_EQ(ctx.sync_venue.orders.size(), 2u);  // stop order-2

        ctx.sync_venue.on_place = [&](const types::OrderRequest& req,
                                      const std::string& id) {
            if (req.type == types::OrderType::kMarket &&
                req.side == Side::kSell) {
                ctx.sync_venue.ack_state = types::OrderState::kFilled;
                strategy.OnFill(ctx,
                                FillOf(id.c_str(), Side::kSell, "1", "15.2"));
            }
        };
        Feed(strategy, ctx, {"13.8", "15.5", "13.5", "15.2"});  // target exit
        ctx.sync_venue.on_place = nullptr;
        ctx.sync_venue.ack_state = types::OrderState::kNew;

        EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
        EXPECT_FALSE(strategy.BusyWithOrders());
        const bool logged_exit = std::ranges::any_of(lines, [](const auto& l) {
            return l.find("long closed by the exit at 15.2") !=
                   std::string::npos;
        });
        EXPECT_TRUE(logged_exit);
    }

    // Synchronous partial fill + synchronous ClosedUnfilled OnOrderUpdate
    // inside PlaceOrder returns to kLong and re-protects the remainder.
    {
        ConfigurableContext ctx;
        ctx.sync_venue.cancel_result = trading::CancelOutcome::kCancelled;
        Breakout strategy(Params());
        Feed(strategy, ctx);  // order-1
        strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
        ASSERT_EQ(ctx.sync_venue.orders.size(), 2u);  // stop order-2

        ctx.sync_venue.on_place = [&](const types::OrderRequest& req,
                                      const std::string& id) {
            if (req.type == types::OrderType::kMarket &&
                req.side == Side::kSell) {
                ctx.sync_venue.on_place = nullptr;
                strategy.OnFill(ctx,
                                FillOf(id.c_str(), Side::kSell, "0.4", "15.2"));
                types::OrderStatus cancelled;
                cancelled.order_id = id;
                cancelled.symbol = kSymbol;
                cancelled.side = Side::kSell;
                cancelled.state = types::OrderState::kCancelled;
                strategy.OnOrderUpdate(ctx, cancelled);
            }
        };
        Feed(strategy, ctx, {"13.8", "15.5", "13.5", "15.2"});
        EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0.6"));
        ASSERT_EQ(ctx.sync_venue.orders.size(), 4u);
        EXPECT_EQ(ctx.sync_venue.orders[3].type, types::OrderType::kStop);
        EXPECT_EQ(ctx.sync_venue.orders[3].quantity, D("0.6"));
    }
}

TEST(Breakout, StartingDustIsIgnoredWithoutAdoptingOrChangingEntrySize) {
    ConfigurableContext ctx;
    ctx.symbol_info = {kSymbol, D("0.01"), D("0.00001"), D("0.0001"), D("10")};
    ctx.sync_venue.balances = {
        {"BTC", D("0.00000995"), D("0.00000995"), {}},
        {"USD", D("1000"), D("1000"), {}},
    };
    ctx.sync_venue.positions = {
        {kSymbol, D("0.00000995"), D("12"), D("0")}};

    Breakout strategy(Params());
    strategy.OnStart(ctx);
    EXPECT_FALSE(strategy.MayAdopt());
    EXPECT_TRUE(strategy.AdoptedPositions().empty());
    EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
    EXPECT_TRUE(ctx.sync_venue.orders.empty());

    Feed(strategy, ctx);  // NR4 arms full entry size without a stop first
    ASSERT_EQ(ctx.sync_venue.orders.size(), 1u);
    EXPECT_EQ(ctx.sync_venue.orders[0].side, Side::kBuy);
    EXPECT_EQ(ctx.sync_venue.orders[0].type, types::OrderType::kStop);
    EXPECT_EQ(ctx.sync_venue.orders[0].quantity, D("1"));
}

TEST(Breakout, PostEntryAndPostExitDustAreTreatedAsFlatWithoutAStop) {
    // 1. Entry partial fill below min_order_size disarmed -> treated as flat,
    // no protective stop placed, next setup can arm.
    {
        ConfigurableContext ctx;
        ctx.symbol_info = {kSymbol, D("0.01"), D("0.001"), D("0.01"), {}};
        ctx.sync_venue.cancel_result = trading::CancelOutcome::kCancelled;
        Breakout strategy(Params());
        Feed(strategy, ctx);  // order-1 armed
        strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "0.005", "13.01"));
        Feed(strategy, ctx, kQuietBar);  // arm_bars expires -> Disarm

        EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
        // No protective sell-stop was placed on the 0.005 dust; instead
        // kQuietBar (itself an NR4) immediately armed the next buy-stop entry.
        ASSERT_EQ(ctx.sync_venue.orders.size(), 2u);
        EXPECT_EQ(ctx.sync_venue.orders[1].side, Side::kBuy);
        EXPECT_EQ(ctx.sync_venue.orders[1].type, types::OrderType::kStop);
        EXPECT_EQ(ctx.sync_venue.orders[1].quantity, D("1"));
    }

    // 2. Post-exit remnant below min_notional (0.5 * 15.2 = 7.6 < 10) after an
    // exit closes unfilled -> treated as flat with no protective stop, and a
    // subsequent NR4 setup arms normally.
    {
        ConfigurableContext ctx;
        ctx.symbol_info = {kSymbol, D("0.01"), D("0.01"), D("0.01"), D("10")};
        ctx.sync_venue.cancel_result = trading::CancelOutcome::kCancelled;
        Breakout strategy(Params());
        Feed(strategy, ctx);  // order-1
        strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
        ASSERT_EQ(ctx.sync_venue.orders.size(), 2u);  // stop order-2

        Feed(strategy, ctx, {"13.8", "15.5", "13.5", "15.2"});  // exit order-3
        ASSERT_EQ(ctx.sync_venue.orders.size(), 3u);
        strategy.OnFill(ctx, FillOf("order-3", Side::kSell, "0.5", "15.2"));
        types::OrderStatus closed;
        closed.order_id = "order-3";
        closed.symbol = kSymbol;
        closed.side = Side::kSell;
        closed.state = types::OrderState::kCancelled;
        strategy.OnOrderUpdate(ctx, closed);

        EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
        EXPECT_FALSE(strategy.BusyWithOrders());
        // No protective stop placed for the 0.5 dust remnant.
        EXPECT_EQ(ctx.sync_venue.orders.size(), 3u);

        // Feed wide bars then an NR4 -> arms a new entry cleanly.
        Feed(strategy, ctx, {"15", "19", "14", "16"});
        Feed(strategy, ctx, {"16", "19", "15", "16"});
        Feed(strategy, ctx, {"16", "20", "14", "16"});
        Feed(strategy, ctx, {"16", "16.5", "15.5", "16"});  // NR4
        ASSERT_EQ(ctx.sync_venue.orders.size(), 4u);
        EXPECT_EQ(ctx.sync_venue.orders[3].side, Side::kBuy);
        EXPECT_EQ(ctx.sync_venue.orders[3].quantity, D("1"));
    }

    // 3. Base-asset fee dust after a lot-rounded market exit is treated as
    // flat with no protective stop.
    {
        ConfigurableContext ctx;
        ctx.symbol_info = {kSymbol, D("0.01"), D("0.0001"), D("0.0001"), {}};
        ctx.sync_venue.cancel_result = trading::CancelOutcome::kCancelled;
        Breakout strategy(Params());
        Feed(strategy, ctx);  // order-1
        types::Fill buy = FillOf("order-1", Side::kBuy, "1", "13.01");
        buy.fee = D("0.00005");
        buy.fee_asset = "BTC";
        strategy.OnFill(ctx, buy);  // mHeld = 0.99995, stop order-2 = 0.9999
        ASSERT_EQ(ctx.sync_venue.orders.size(), 2u);
        EXPECT_EQ(ctx.sync_venue.orders[1].quantity, D("0.9999"));

        Feed(strategy, ctx, {"13.8", "15.5", "13.5", "15.2"});  // exit order-3
        ASSERT_EQ(ctx.sync_venue.orders.size(), 3u);
        EXPECT_EQ(ctx.sync_venue.orders[2].quantity, D("0.9999"));
        strategy.OnFill(ctx, FillOf("order-3", Side::kSell, "0.9999", "15.2"));

        EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
        EXPECT_FALSE(strategy.BusyWithOrders());
        EXPECT_EQ(ctx.sync_venue.orders.size(), 3u);
    }

    // 4. Without a base-asset fee, a sub-lot partial remainder on an active
    // exit is not prematurely zeroed before the final partial fill arrives.
    {
        std::vector<std::string> errors;
        ConfigurableContext ctx;
        ctx.symbol_info = {kSymbol, D("0.01"), D("0.01"), D("0.01"), {}};
        ctx.log = LogContext(
            "breakout", [&](LogContext::Level level, std::string_view line) {
                if (level == LogContext::Level::kError) {
                    errors.emplace_back(line);
                }
            });
        ctx.sync_venue.cancel_result = trading::CancelOutcome::kCancelled;
        Breakout strategy(Params());
        Feed(strategy, ctx);  // order-1
        strategy.OnFill(ctx, FillOf("order-1", Side::kBuy, "1", "13.01"));
        Feed(strategy, ctx, {"13.8", "15.5", "13.5", "15.2"});  // exit order-3

        strategy.OnFill(ctx, FillOf("order-3", Side::kSell, "0.995", "15.2"));
        EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0.005"));
        EXPECT_TRUE(strategy.BusyWithOrders());

        strategy.OnFill(ctx, FillOf("order-3", Side::kSell, "0.005", "15.2"));
        EXPECT_EQ(strategy.HeldPositions()->at(kSymbol), D("0"));
        EXPECT_FALSE(strategy.BusyWithOrders());
        EXPECT_TRUE(errors.empty());
    }
}

namespace {

// A risk gate closing a breakout's position in two parts, through the whole
// Runner stack on a venue that shorts (so a competing sell would open one).
// The gate cancels the protective stop and refuses a replacement and a market
// exit while its close works; the breakout must end where the venue does.
class BreakoutGateClose : public ::testing::Test {
   protected:
    static constexpr std::chrono::minutes kStep{1};

    // Long 10 SPY from 13.01 with the stop resting at 10.98 (ord-2), then,
    // ten seconds into the second bar after the entry, a quote at 11.5: a
    // loss of 15.1 against max_loss_per_position of 15, so the gate has
    // cancelled the stop and its close (ord-3) rests unfilled.
    void SetUp() override {
        auto hours = std::make_shared<const types::MarketHours>(
            std::make_shared<types::UsEquityCalendar>(), false);
        data = std::make_shared<kestrel::testing::GateCloseDataSource>(hours);
        // Ranges of 4, 3, 5 and 4; the first bar fed (range 2) is then an
        // NR4 with its high at 13 and its low at 11.
        now = *types::ParseIso8601("2026-01-07T14:30:00Z");
        for (const auto& [high, low] :
             std::vector<std::pair<const char*, const char*>>{
                 {"14", "10"}, {"13", "10"}, {"15", "10"}, {"14", "10"}}) {
            types::Bar bar;
            bar.open_time = now;
            bar.open = bar.close = D("12");
            bar.high = D(high);
            bar.low = D(low);
            bar.volume = D("10");
            data->history.push_back(bar);
            now += kStep;
        }
        venue = std::make_shared<kestrel::testing::StagedMarginVenue>();
        venue->clock = [this] { return now; };

        BreakoutParams params;
        params.symbol = "SPY";
        params.quantity = D("10");
        params.timeframe = Timeframe::kM1;
        params.target_multiple = D("0");
        params.max_hold_bars = max_hold_bars;

        trading::RiskLimits risk;
        risk.shorts = true;
        risk.watch_interval = std::chrono::milliseconds::zero();
        risk.max_loss_per_position = D("15");

        RunnerOptions options;
        options.risk = risk;
        options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
        options.fill_poll_interval = std::chrono::milliseconds::zero();
        options.holdings_check_interval = std::chrono::milliseconds::zero();

        auto breakout = std::make_unique<Breakout>(params);
        strategy = breakout.get();
        runner = std::make_unique<Runner>(data, venue, std::move(breakout),
                                          options, [this] { return now; });
        ASSERT_OK(runner->Begin());

        now += kStep;
        Quote("12");
        Bar("12", "13", "11", "12");
        ASSERT_EQ(venue->orders.size(), 1u);
        ASSERT_EQ(venue->orders[0].side, Side::kBuy);
        ASSERT_EQ(venue->orders[0].stop_price, D("13.01"));

        now += std::chrono::seconds(10);
        venue->FillPart("ord-1", D("10"), D("13.01"));
        runner->Drain();
        ASSERT_EQ(venue->orders.size(), 2u);
        ASSERT_EQ(venue->orders[1].side, Side::kSell);
        ASSERT_EQ(venue->orders[1].stop_price, D("10.98"));

        // A quiet bar, so that the next one counts as a bar held.
        now += std::chrono::seconds(50);
        Quote("13");
        Bar("13", "13.1", "12.9", "13");
        ASSERT_EQ(venue->orders.size(), 2u);

        venue->stage_market_sells = true;
        now += std::chrono::seconds(10);
        Quote("11.5");
        ASSERT_EQ(venue->orders.size(), 3u);
        ASSERT_EQ(venue->orders[2].type, types::OrderType::kMarket);
        ASSERT_EQ(venue->orders[2].side, Side::kSell);
        ASSERT_EQ(venue->orders[2].quantity, D("10"));
        ASSERT_TRUE(runner->RiskGate()->ClosingPosition("SPY"));
        ASSERT_TRUE(RestingSells().size() == 1 &&
                    RestingSells()[0].order_id == "ord-3");
    }
    void TearDown() override { runner->End(); }

    void Quote(const char* price) {
        types::Quote quote;
        quote.symbol = "SPY";
        quote.venue = "gate-feed";
        quote.received_time = now;
        quote.bid = quote.ask = quote.last = D(price);
        data->quote_cb(quote);
        runner->Drain();
    }
    // A bar closing now.
    void Bar(const char* open, const char* high, const char* low,
             const char* close) {
        types::Bar bar;
        bar.open_time = now - kStep;
        bar.open = D(open);
        bar.high = D(high);
        bar.low = D(low);
        bar.close = D(close);
        bar.volume = D("10");
        data->bar_cb("SPY", Timeframe::kM1, bar);
        runner->Drain();
    }
    types::Decimal StrategyHolds() const {
        return strategy->HeldPositions()->at("SPY");
    }
    // The venue's resting sell orders: what could still sell the position.
    std::vector<types::OrderStatus> RestingSells() const {
        std::vector<types::OrderStatus> out;
        for (const auto& order : venue->open_orders) {
            if (order.side == Side::kSell && types::IsActive(order.state)) {
                out.push_back(order);
            }
        }
        return out;
    }

    std::size_t max_hold_bars = 0;  // set before SetUp
    kestrel::testing::ErrorLines errors;
    types::Timestamp now;
    std::shared_ptr<kestrel::testing::GateCloseDataSource> data;
    std::shared_ptr<kestrel::testing::StagedMarginVenue> venue;
    std::unique_ptr<Runner> runner;
    const Breakout* strategy = nullptr;
};

TEST_F(BreakoutGateClose, NothingCompetesWithACloseFillingInParts) {
    // The first part fills, then a bar closes above the stop's level with the
    // close still working: neither a new stop nor a market exit reaches the
    // venue.
    now += std::chrono::seconds(5);
    venue->FillPart("ord-3", D("4"), D("11.5"));
    runner->Drain();
    EXPECT_EQ(venue->orders.size(), 3u);

    now += std::chrono::seconds(45);
    Bar("11.5", "11.7", "11.4", "11.6");
    EXPECT_EQ(venue->orders.size(), 3u);
    EXPECT_EQ(venue->HeldQuantity("SPY"), D("6"));
    EXPECT_EQ(StrategyHolds(), D("6"));
    EXPECT_TRUE(runner->RiskGate()->ClosingPosition("SPY"));
    // It asked first: the gate refused nothing, and nothing was an error.
    EXPECT_EQ(errors.Count(""), 0u);

    // The rest fills: flat at the venue and in the strategy, nothing resting.
    now += std::chrono::seconds(1);
    venue->FillPart("ord-3", D("6"), D("11.5"));
    runner->Drain();
    EXPECT_EQ(venue->HeldQuantity("SPY"), D("0"));
    EXPECT_EQ(StrategyHolds(), D("0"));
    EXPECT_TRUE(RestingSells().empty());
    EXPECT_FALSE(runner->RiskGate()->ClosingPosition("SPY"));

    // And it stays so: the later bars sell nothing more.
    for (int i = 0; i < 3; ++i) {
        now += kStep;
        Bar("11.6", "13.6", "9.6", "11.6");
    }
    EXPECT_EQ(venue->HeldQuantity("SPY"), D("0"));
    EXPECT_TRUE(RestingSells().empty());
    for (std::size_t i = 3; i < venue->orders.size(); ++i) {
        EXPECT_NE(venue->orders[i].side, Side::kSell) << "order " << i + 1;
    }
}

TEST_F(BreakoutGateClose, AClosesCancelledPartwayLeavesTheRestProtectedOrSold) {
    // The close sells 4 and is then cancelled with 6 left. The breakout must
    // not leave the 6 unprotected, nor sell more than the 6.
    now += std::chrono::seconds(5);
    venue->FillPart("ord-3", D("4"), D("11.5"));
    runner->Drain();
    now += std::chrono::seconds(5);
    venue->stage_market_sells = false;
    venue->fill_price = D("11.6");
    ASSERT_OK(venue->CancelOrder("ord-3"));
    runner->Drain();
    EXPECT_FALSE(runner->RiskGate()->ClosingPosition("SPY"));

    // The next bar puts the stop back, for the 6 and at the same level.
    now += std::chrono::seconds(40);
    Quote("11.6");
    Bar("11.6", "11.7", "11.5", "11.6");
    EXPECT_EQ(venue->HeldQuantity("SPY"), D("6"));
    EXPECT_EQ(StrategyHolds(), D("6"));
    ASSERT_EQ(RestingSells().size(), 1u);
    EXPECT_EQ(RestingSells()[0].type, types::OrderType::kStop);
    EXPECT_EQ(RestingSells()[0].quantity, D("6"));
    EXPECT_EQ(RestingSells()[0].stop_price, D("10.98"));
    EXPECT_EQ(errors.Count(""), 0u);

    // And it rests alone on the bars after.
    for (int i = 0; i < 2; ++i) {
        now += kStep;
        Quote("11.6");
        Bar("11.6", "11.7", "11.5", "11.6");
    }
    EXPECT_EQ(venue->HeldQuantity("SPY"), D("6"));
    EXPECT_EQ(RestingSells().size(), 1u);
}

// The same, with an exit of the breakout's own falling due while the close
// works (max_hold_bars = 1: the first bar after the entry).
class BreakoutGateCloseWithAnExitDue : public BreakoutGateClose {
   protected:
    BreakoutGateCloseWithAnExitDue() { max_hold_bars = 1; }
};

TEST_F(BreakoutGateCloseWithAnExitDue, TheExitWaitsForTheCloseAndIsNotNeeded) {
    now += std::chrono::seconds(5);
    venue->FillPart("ord-3", D("4"), D("11.5"));
    runner->Drain();

    // Held long enough, with the close's order still working: no market
    // sell of its own beside it.
    now += std::chrono::seconds(45);
    Bar("11.5", "11.7", "11.4", "11.6");
    EXPECT_EQ(venue->orders.size(), 3u);
    EXPECT_EQ(venue->HeldQuantity("SPY"), D("6"));
    EXPECT_EQ(errors.Count(""), 0u);

    now += std::chrono::seconds(1);
    venue->FillPart("ord-3", D("6"), D("11.5"));
    runner->Drain();
    EXPECT_EQ(venue->HeldQuantity("SPY"), D("0"));
    EXPECT_EQ(StrategyHolds(), D("0"));

    // The exit that waited has nothing left to sell.
    for (int i = 0; i < 2; ++i) {
        now += kStep;
        Bar("11.6", "13.6", "9.6", "11.6");
    }
    EXPECT_EQ(venue->HeldQuantity("SPY"), D("0"));
    for (std::size_t i = 3; i < venue->orders.size(); ++i) {
        EXPECT_NE(venue->orders[i].side, Side::kSell) << "order " << i + 1;
    }
}

TEST_F(BreakoutGateCloseWithAnExitDue, TheExitSellsWhatACancelledCloseLeft) {
    now += std::chrono::seconds(5);
    venue->FillPart("ord-3", D("4"), D("11.5"));
    runner->Drain();
    kestrel::testing::ErrorLines warnings(spdlog::level::warn);
    now += std::chrono::seconds(45);
    Bar("11.5", "11.7", "11.4", "11.6");
    ASSERT_EQ(venue->orders.size(), 3u);
    EXPECT_EQ(warnings.Count("exit (held long enough) deferred: the risk "
                             "gate is closing the position"),
              1u);

    // The close is cancelled with 6 left: the exit that waited sells them on
    // the next bar, and no more.
    now += std::chrono::seconds(5);
    venue->stage_market_sells = false;
    venue->fill_price = D("11.6");
    ASSERT_OK(venue->CancelOrder("ord-3"));
    runner->Drain();
    now += std::chrono::seconds(55);
    Quote("11.6");
    Bar("11.6", "11.7", "11.5", "11.6");
    ASSERT_EQ(venue->orders.size(), 4u);
    EXPECT_EQ(venue->orders[3].type, types::OrderType::kMarket);
    EXPECT_EQ(venue->orders[3].side, Side::kSell);
    EXPECT_EQ(venue->orders[3].quantity, D("6"));
    EXPECT_EQ(venue->HeldQuantity("SPY"), D("0"));
    EXPECT_EQ(StrategyHolds(), D("0"));
    EXPECT_TRUE(RestingSells().empty());
    EXPECT_EQ(errors.Count(""), 0u);
}

TEST(Breakout,
     TargetVolSizesAtTriggerShrinksAllocationOnLossAndWorksForShorts) {
    // Two consecutive NR4 setups on a 10,000 USD account with allocation = 100,
    // uncapped quantity = 0, vol_bars = 3, target_vol = 100 (high enough to hit
    // the 99% capital cap at trigger 13.01: 99 / 13.01 = 7.6095 units, costing
    // 98.999595 <= 100 even though trigger 13.01 > prior close 12!).
    const auto two_losses = Nr4Then({{"12.5", "14", "12.4", "13.8"},
                                     {"13", "13.2", "10.5", "12"},
                                     {"12", "14", "10", "12"},
                                     {"12", "15", "10", "12"},
                                     {"12", "14", "10", "12"},
                                     {"12", "13", "11", "12"},  // 2nd NR4
                                     {"12.5", "14", "12.4", "13.8"},
                                     {"13", "13.2", "10.5", "11"},
                                     {"11", "11", "11", "11"}});
    auto params = Params();
    params.quantity = types::Decimal();  // uncapped
    params.target_vol = D("100");
    params.vol_bars = 3;
    params.allocation = D("100");
    EXPECT_GE(Breakout(params).Needs().warmup_bars, 4u);

    auto res = backtest::RunBacktest(
        two_losses, std::make_unique<Breakout>(params), Options(14));
    ASSERT_OK(res);
    ASSERT_EQ(res->fills.size(), 4u);
    EXPECT_EQ(res->fills[0].quantity, D("7.6095"));
    // Trade 1 stops out at 10.98 (losing 7.6095 * 2.03 = 15.447285 USD), so
    // remaining allocation = 84.552715 -> 0.99 * 84.552715 / 13.01 = 6.4340.
    EXPECT_EQ(res->fills[2].quantity, D("6.434"));

    // Short breakout (`direction = kShort`) uses raw positive bars for return
    // volatility (not negated mirrored closes) and shrinks allocation on loss.
    AllowShort shorts;
    const auto two_short_losses =
        Nr4Then({{"11.5", "11.6", "10", "10.2"},
                 {"11", "13.5", "10.8", "12"},  // stop at 13.02
                 {"12", "14", "10", "12"},
                 {"12", "15", "10", "12"},
                 {"12", "14", "10", "12"},
                 {"12", "13", "11", "12"},  // 2nd NR4
                 {"11.5", "11.6", "10", "10.2"},
                 {"11", "13.5", "10.8", "12"},
                 {"12", "12", "12", "12"}});
    auto short_params = params;
    short_params.direction = BreakoutParams::Direction::kShort;
    auto short_res = backtest::RunBacktest(
        two_short_losses, std::make_unique<Breakout>(short_params),
        Options(14));
    ASSERT_OK(short_res);
    ASSERT_EQ(short_res->fills.size(), 4u);
    // Short trigger 10.99: 99 / 10.99 = 9.0081 units; stops at 13.02 (losing
    // 9.0081 * 2.03 = 18.286443) -> remaining 81.713557 -> 0.99 * 81.713557 /
    // 10.99 = 80.89642143 / 10.99 = 7.3609 units.
    EXPECT_EQ(short_res->fills[0].quantity, D("9.0081"));
    EXPECT_EQ(short_res->fills[2].quantity, D("7.3609"));

    // Also covers confirm = kCloses (EnterAtMarket), entry = kThrowback
    // (ArmThrowback), and reverse = true (Reverse) with target_vol.
    auto closes_params = params;
    closes_params.confirm = BreakoutParams::Confirm::kCloses;
    closes_params.confirm_closes = 1;
    auto closes_res = backtest::RunBacktest(
        Nr4Then({{"12.5", "14", "12.4", "13.8"},
                 {"13.8", "16", "13.5", "15.9"},
                 {"15.9", "16", "15.8", "15.9"}}),
        std::make_unique<Breakout>(closes_params), Options(8));
    ASSERT_OK(closes_res);
    ASSERT_GE(closes_res->fills.size(), 1u);
    // Market entry after close 13.8: 99 / 13.8 = 7.1739 units.
    EXPECT_EQ(closes_res->fills[0].quantity, D("7.1739"));

    auto tb_params = params;
    tb_params.entry = BreakoutParams::Entry::kThrowback;
    auto tb_res = backtest::RunBacktest(
        Nr4Then({{"12.5", "14", "12.4", "13.8"},
                 {"13.5", "13.6", "12.8", "13.4"},
                 {"13.4", "15.5", "13.3", "15.2"},
                 {"15.2", "15.2", "15.2", "15.2"}}),
        std::make_unique<Breakout>(tb_params), Options(9));
    ASSERT_OK(tb_res);
    ASSERT_GE(tb_res->fills.size(), 1u);
    // Throwback limit at setup high 13.00: 99 / 13.00 = 7.6153 units.
    EXPECT_EQ(tb_res->fills[0].quantity, D("7.6153"));

    auto rev_params = params;
    rev_params.reverse = true;
    auto rev_res = backtest::RunBacktest(
        Nr4Then({{"12.5", "14", "12.4", "13.8"},
                 {"13", "13.2", "10.5", "11"},
                 {"11", "13.5", "11", "13.5"},
                 {"13.5", "13.5", "13.5", "13.5"}}),
        std::make_unique<Breakout>(rev_params), Options(9));
    ASSERT_OK(rev_res);
    ASSERT_EQ(rev_res->fills.size(), 4u);
    EXPECT_EQ(rev_res->fills[0].quantity, D("7.6095"));
    // Reversal short sized at stop fill price 10.98 from remaining 84.552715:
    // 0.99 * 84.552715 / 10.98 = 7.6236 units.
    EXPECT_EQ(rev_res->fills[2].quantity, D("7.6236"));
}

}  // namespace

}  // namespace kestrel::strategy
