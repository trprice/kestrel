#include "kestrel/backtest/backtest.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "kestrel/config/configuration.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/strategy/ma_crossover.hpp"
#include "kestrel/types/market_hours.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using backtest::BacktestOptions;
using backtest::ReplayDataSource;
using backtest::RunBacktest;
using kestrel::testing::D;
using types::ErrorCategory;
using types::Side;
using types::Timeframe;

constexpr const char* kSymbol = "BTC/USD";

types::Timestamp Hour(int h) { return types::FromEpochSeconds(h * 3600); }

types::Bar BarAt(int hour, const char* close) {
    types::Bar bar;
    bar.open_time = Hour(hour);
    bar.open = bar.high = bar.low = bar.close = D(close);
    return bar;
}

// Hourly bars; the index in `closes` is the hour.
std::vector<types::Bar> Series(const std::vector<const char*>& closes) {
    std::vector<types::Bar> bars;
    for (std::size_t i = 0; i < closes.size(); ++i) {
        bars.push_back(BarAt(static_cast<int>(i), closes[i]));
    }
    return bars;
}

std::shared_ptr<ReplayDataSource> Data(const std::vector<const char*>& closes) {
    auto data = std::make_shared<ReplayDataSource>();
    data->AddBars(kSymbol, Timeframe::kH1, Series(closes));
    data->SetSymbolInfo({kSymbol, D("0.01"), D("0.00000001"), D("0.0001"), {}});
    return data;
}

std::unique_ptr<strategy::MaCrossover> Sma() {
    strategy::MaCrossoverParams p;
    p.symbol = kSymbol;
    p.timeframe = Timeframe::kH1;
    p.fast_period = 2;
    p.slow_period = 3;
    p.quantity = D("0.5");
    return std::make_unique<strategy::MaCrossover>(p);
}

// Hours 0-3 are warmup. Fast crosses above slow when hour 5 closes at 20, and
// back below when hour 7 closes at 5.
const std::vector<const char*> kCloses = {"10", "10", "10", "10",
                                          "10", "20", "20", "5"};

BacktestOptions Options() {
    BacktestOptions o;
    o.start = Hour(4);
    o.end = Hour(8);
    o.paper.slippage = D("0");
    o.paper.maker_fee_rate = D("0");
    o.paper.taker_fee_rate = D("0");
    return o;
}

TEST(ReplayDataSourceTest, GetBarsNeverShowsTheFuture) {
    auto data = Data(kCloses);
    auto all = data->GetBars(kSymbol, Timeframe::kH1, Hour(0), Hour(8));
    ASSERT_OK(all);
    EXPECT_EQ(all->size(), 8u);  // no clock set yet

    data->SetTime(Hour(5));  // hour 4's bar closes exactly now
    auto seen = data->GetBars(kSymbol, Timeframe::kH1, Hour(0), Hour(8));
    ASSERT_OK(seen);
    ASSERT_EQ(seen->size(), 5u);
    EXPECT_EQ(seen->back().open_time, Hour(4));

    data->SetTime(Hour(5) + std::chrono::minutes(30));  // hour 5 still forming
    seen = data->GetBars(kSymbol, Timeframe::kH1, Hour(0), Hour(8));
    ASSERT_OK(seen);
    EXPECT_EQ(seen->size(), 5u);
}

TEST(ReplayDataSourceTest, EmitReachesOnlyMatchingSubscriptions) {
    auto data = Data(kCloses);
    std::vector<types::Timestamp> got;
    auto sub = data->StreamBars(
        {kSymbol}, Timeframe::kH1,
        [&](const types::Symbol&, Timeframe, const types::Bar& b) {
            got.push_back(b.open_time);
        });
    ASSERT_OK(sub);
    EXPECT_TRUE(data->Emit(kSymbol, Timeframe::kH1, BarAt(1, "1")));
    EXPECT_FALSE(data->Emit("ETH/USD", Timeframe::kH1, BarAt(2, "1")));
    EXPECT_FALSE(data->Emit(kSymbol, Timeframe::kM5, BarAt(3, "1")));
    EXPECT_EQ(got, std::vector<types::Timestamp>{Hour(1)});

    (*sub)->Stop();
    EXPECT_FALSE(data->Emit(kSymbol, Timeframe::kH1, BarAt(4, "1")));
}

TEST(ReplayDataSourceTest, SortsBars) {
    ReplayDataSource data;
    data.AddBars(kSymbol, Timeframe::kH1, {BarAt(2, "2"), BarAt(1, "1")});
    EXPECT_EQ(data.Series(kSymbol, Timeframe::kH1).front().open_time, Hour(1));
    EXPECT_TRUE(data.Series("ETH/USD", Timeframe::kH1).empty());

    auto info = data.GetSymbolInfo(kSymbol);
    ASSERT_FALSE(info);
    EXPECT_EQ(info.error().category, ErrorCategory::kNotFound);
}

types::Quote QuoteAt(int minute, const char* bid, const char* ask,
                     std::int64_t seq = 0) {
    types::Quote q;
    q.symbol = kSymbol;
    q.venue = "replay";
    q.seq = seq;
    q.received_time = Hour(0) + std::chrono::minutes(minute);
    q.bid = D(bid);
    q.ask = D(ask);
    return q;
}

TEST(ReplayDataSourceTest, SortsQuotesAndEmitsToTheSubscription) {
    ReplayDataSource data;
    data.AddQuotes(kSymbol, {QuoteAt(5, "1", "2", 3), QuoteAt(1, "1", "2", 2),
                             QuoteAt(1, "1", "2", 1)});
    const auto& stored = data.QuotesFor(kSymbol);
    ASSERT_EQ(stored.size(), 3u);
    EXPECT_EQ(stored[0].seq, 1);  // ties on time keep arrival (seq) order
    EXPECT_EQ(stored[1].seq, 2);
    EXPECT_EQ(stored[2].seq, 3);
    EXPECT_TRUE(data.QuotesFor("ETH/USD").empty());

    EXPECT_FALSE(data.EmitQuote(stored[0]));  // nothing subscribed yet
    std::vector<std::int64_t> got;
    auto sub = data.StreamQuotes(
        {kSymbol}, [&](const types::Quote& q) { got.push_back(q.seq); });
    ASSERT_OK(sub);
    EXPECT_TRUE(data.EmitQuote(stored[0]));
    auto other = stored[1];
    other.symbol = "ETH/USD";
    EXPECT_FALSE(data.EmitQuote(other));
    EXPECT_EQ(got, std::vector<std::int64_t>{1});

    (*sub)->Stop();
    EXPECT_FALSE(data.EmitQuote(stored[1]));
}

types::MarketTrade TradeAt(std::int64_t id, int ms, const char* price,
                           Side taker) {
    types::MarketTrade t;
    t.trade_id = id;
    t.time = types::FromEpochMillis(1'700'000'000'000 + ms);
    t.price = D(price);
    t.quantity = D("0.004");
    t.taker_side = taker;
    return t;
}

TEST(QuotesFromTradesTest, EachTradeSetsTheSideItTookAndIsTheLastTrade) {
    const std::vector<types::MarketTrade> trades = {
        TradeAt(1, 0, "100.00", Side::kSell),   // bid 100, no ask yet
        TradeAt(2, 10, "100.05", Side::kBuy),   // ask 100.05
        TradeAt(3, 20, "100.01", Side::kSell),  // bid moves up
    };
    const auto quotes =
        backtest::QuotesFromTrades("ZEC/USDT", "binanceus", trades, D("0.01"));
    ASSERT_EQ(quotes.size(), 3u);
    EXPECT_EQ(quotes[0].bid, D("100.00"));
    EXPECT_FALSE(quotes[0].ask);
    EXPECT_EQ(quotes[1].bid, D("100.00"));
    EXPECT_EQ(quotes[1].ask, D("100.05"));
    EXPECT_EQ(quotes[2].bid, D("100.01"));
    EXPECT_EQ(quotes[2].ask, D("100.05"));
    for (std::size_t i = 0; i < quotes.size(); ++i) {
        EXPECT_EQ(quotes[i].symbol, "ZEC/USDT");
        EXPECT_EQ(quotes[i].venue, "binanceus");
        EXPECT_EQ(quotes[i].seq, static_cast<std::int64_t>(i) + 1);
        EXPECT_EQ(quotes[i].last, trades[i].price);
        EXPECT_EQ(quotes[i].last_size, trades[i].quantity);
        EXPECT_EQ(quotes[i].last_taker_side, trades[i].taker_side);
        EXPECT_EQ(quotes[i].exchange_time, trades[i].time);
        EXPECT_EQ(quotes[i].received_time, trades[i].time);
    }
}

TEST(QuotesFromTradesTest, ATradeThroughTheOtherSideMovesItATickAway) {
    const std::vector<types::MarketTrade> trades = {
        TradeAt(1, 0, "100.00", Side::kSell),
        TradeAt(2, 10, "100.05", Side::kBuy),
        TradeAt(3, 20, "100.10", Side::kSell),  // the bid is now above the ask
        TradeAt(4, 30, "99.90", Side::kBuy),    // the ask is now below the bid
    };
    const auto quotes =
        backtest::QuotesFromTrades("ZEC/USDT", "binanceus", trades, D("0.01"));
    EXPECT_EQ(quotes[2].bid, D("100.10"));
    EXPECT_EQ(quotes[2].ask, D("100.11"));
    EXPECT_EQ(quotes[3].ask, D("99.90"));
    EXPECT_EQ(quotes[3].bid, D("99.89"));
    for (const auto& q : quotes) {
        if (q.bid && q.ask) {
            EXPECT_LT(*q.bid, *q.ask);
        }
    }
}

// These fill at the close an order was placed on (fill_at_close), the
// arithmetic the expectations below use; the default is checked further on.
BacktestOptions AtClose() {
    auto o = Options();
    o.fill_at_close = true;
    return o;
}

TEST(BacktestTest, RunsAMaCrossoverEndToEnd) {
    auto result = RunBacktest(Data(kCloses), Sma(), AtClose());
    ASSERT_OK(result);

    EXPECT_EQ(result->bars_replayed, 4u);
    ASSERT_EQ(result->fills.size(), 2u);
    EXPECT_EQ(result->fills[0].side, Side::kBuy);
    EXPECT_EQ(result->fills[0].price, D("20"));  // hour 5's close
    EXPECT_EQ(result->fills[0].time, Hour(6));
    EXPECT_EQ(result->fills[0].quantity, D("0.5"));
    EXPECT_EQ(result->fills[1].side, Side::kSell);
    EXPECT_EQ(result->fills[1].price, D("5"));  // hour 7's close
    EXPECT_EQ(result->fills[1].time, Hour(8));

    // The paper venue reports open positions only, so the closed trade shows
    // up in the cash balance: 0.5 * (5 - 20) = -7.5.
    EXPECT_TRUE(result->positions.empty());

    bool found_usd = false;
    for (const auto& balance : result->balances) {
        if (balance.asset == "USD") {
            found_usd = true;
            EXPECT_EQ(balance.total, D("9992.5"));
        }
    }
    EXPECT_TRUE(found_usd);
}

TEST(BacktestTest, SummarizesTheRun) {
    auto result = RunBacktest(Data(kCloses), Sma(), AtClose());
    ASSERT_OK(result);
    ASSERT_OK(result->summary);
    const auto& s = *result->summary;

    EXPECT_EQ(s.quote_asset, "USD");
    EXPECT_EQ(s.start_time, Hour(5));  // the first bar replayed closes
    EXPECT_EQ(s.end_time, Hour(8));
    EXPECT_EQ(s.start_equity, D("10000"));
    EXPECT_EQ(s.end_equity, D("9992.5"));  // the venue's USD balance
    EXPECT_EQ(s.hold_equity, D("10000"));  // nothing but cash to hold
    EXPECT_EQ(s.realized, D("-7.5"));
    EXPECT_EQ(s.unrealized, D("0"));
    EXPECT_EQ(s.fills, 2u);
    EXPECT_EQ(s.closing_fills, 1u);
    EXPECT_EQ(s.winning_fills, 0u);
    // 0.5 BTC bought at 20 is worth 10 at hour 7's close of 20 and 2.5 at
    // hour 8's close of 5: equity falls from 10000 to 9992.5.
    EXPECT_EQ(s.max_drawdown, D("7.5"));
    // Every minute from hour 5 to hour 8.
    ASSERT_EQ(s.curve.size(), 181u);
    EXPECT_EQ(s.curve.front().time, Hour(5));
    EXPECT_EQ(s.curve.back().time, Hour(8));
    EXPECT_EQ(s.curve.back().equity, D("9992.5"));
}

TEST(BacktestTest, AppliesSlippageAndFees) {
    auto options = AtClose();
    options.paper.slippage = D("0.01");
    options.paper.taker_fee_rate = D("0.001");
    auto result = RunBacktest(Data(kCloses), Sma(), options);
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 2u);
    EXPECT_EQ(result->fills[0].price, D("20.2"));  // ask * 1.01
    EXPECT_EQ(result->fills[0].fee, D("0.0101"));  // 0.1% of 10.1
    EXPECT_EQ(result->fills[1].price, D("4.95"));  // bid * 0.99
}

TEST(BacktestTest, AnOrderPlacedOnACloseFillsAtTheNextOpen) {
    // The up-cross at hour 5's close buys at hour 6's open; the down-cross at
    // hour 7's close (5) sells at hour 8's open, 6, not at that close.
    auto data = std::make_shared<ReplayDataSource>();
    auto bars = Series(kCloses);
    types::Bar next = BarAt(8, "7");
    next.open = D("6");
    next.low = D("6");
    bars.push_back(next);
    data->AddBars(kSymbol, Timeframe::kH1, bars);
    data->SetSymbolInfo({kSymbol, D("0.01"), D("0.00000001"), D("0.0001"), {}});
    auto options = Options();
    options.end = Hour(9);
    auto result = RunBacktest(data, Sma(), options);
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 2u);
    EXPECT_EQ(result->fills[0].price, D("20"));
    EXPECT_EQ(result->fills[0].time, Hour(6));
    EXPECT_EQ(result->fills[1].side, Side::kSell);
    EXPECT_EQ(result->fills[1].price, D("6"));
    EXPECT_EQ(result->fills[1].time, Hour(8));
}

TEST(BacktestTest, AnOrderPlacedOnTheLastCloseDoesNotFill) {
    // Nothing is replayed after hour 7's close, so its sell never trades.
    auto result = RunBacktest(Data(kCloses), Sma(), Options());
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].side, Side::kBuy);
    ASSERT_EQ(result->positions.size(), 1u);
    EXPECT_EQ(result->positions[0].quantity, D("0.5"));
}

TEST(BacktestTest, IsRepeatable) {
    auto a = RunBacktest(Data(kCloses), Sma(), Options());
    auto b = RunBacktest(Data(kCloses), Sma(), Options());
    ASSERT_OK(a);
    ASSERT_OK(b);
    ASSERT_EQ(a->fills.size(), b->fills.size());
    for (std::size_t i = 0; i < a->fills.size(); ++i) {
        EXPECT_EQ(a->fills[i].price, b->fills[i].price);
        EXPECT_EQ(a->fills[i].time, b->fills[i].time);
    }
}

TEST(BacktestTest, OnlyReplaysTheRequestedRange) {
    // Hours 5 and 6 have fast > slow in warmup; starting at hour 7 (fast <
    // slow) never trades those warmup bars.
    auto after_trend = Options();
    after_trend.start = Hour(7);
    auto late = RunBacktest(Data(kCloses), Sma(), after_trend);
    ASSERT_OK(late);
    EXPECT_EQ(late->bars_replayed, 1u);
    EXPECT_TRUE(late->fills.empty());

    // Starting mid-trend at hour 6 skips hour 5's cross (no fill at hour 6)
    // and enters on hour 6's close, filling at hour 7's open.
    auto mid_trend = Options();
    mid_trend.start = Hour(6);
    auto mid = RunBacktest(Data(kCloses), Sma(), mid_trend);
    ASSERT_OK(mid);
    EXPECT_EQ(mid->bars_replayed, 2u);
    ASSERT_EQ(mid->fills.size(), 1u);
    EXPECT_EQ(mid->fills[0].side, Side::kBuy);
    EXPECT_EQ(mid->fills[0].time, Hour(7));
    EXPECT_EQ(mid->fills[0].price, D("5"));

    // Stopping at hour 5 excludes hour 5's rise and later bars.
    auto before_trend = Options();
    before_trend.end = Hour(5);
    auto early = RunBacktest(Data(kCloses), Sma(), before_trend);
    ASSERT_OK(early);
    EXPECT_EQ(early->bars_replayed, 1u);
    EXPECT_TRUE(early->fills.empty());
}

TEST(BacktestTest, TheRiskGateAppliesInBacktests) {
    auto options = Options();
    options.risk = trading::RiskLimits{};
    options.risk->max_order_notional = D("5");  // the buy is 0.5 * 20 = 10
    auto result = RunBacktest(Data(kCloses), Sma(), options);
    ASSERT_OK(result);
    EXPECT_TRUE(result->fills.empty());
}

TEST(BacktestTest, FailsWithoutSymbolInfo) {
    auto data = std::make_shared<ReplayDataSource>();
    data->AddBars(kSymbol, Timeframe::kH1, Series(kCloses));
    // The runner checks every symbol before it starts.
    auto result = RunBacktest(data, Sma(), Options());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().category, ErrorCategory::kNotFound);
    EXPECT_NE(result.error().message.find(kSymbol), std::string::npos);
}

// A market open from 04:30 to 06:30 UTC on 1970-01-01 only.
class EarlyCalendar : public types::TradingCalendar {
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

// Buys on every bar, and notes the session hooks and when they came.
class SessionBuyer : public strategy::Strategy {
   public:
    std::string_view Name() const override { return "session_buyer"; }
    strategy::Requirements Needs() const override {
        strategy::Requirements r;
        r.symbols = {kSymbol};
        r.bar_timeframes = {Timeframe::kH1};
        r.warmup_bars = 1;
        return r;
    }
    void OnBar(strategy::Context& context, const types::Symbol&, Timeframe,
               const types::Bar&) override {
        types::OrderRequest r;
        r.symbol = kSymbol;
        r.side = types::Side::kBuy;
        r.type = types::OrderType::kMarket;
        r.quantity = D("0.01");
        events.push_back(
            "bar " + types::FormatIso8601(context.Now()) +
            (context.Venue().PlaceOrder(r) ? " bought" : " refused"));
    }
    void OnSessionOpen(strategy::Context& context) override {
        events.push_back("open " + types::FormatIso8601(context.Now()));
    }
    void OnSessionClosing(strategy::Context& context,
                          types::Timestamp) override {
        events.push_back("closing " + types::FormatIso8601(context.Now()));
    }
    std::vector<std::string>& events;
    explicit SessionBuyer(std::vector<std::string>& out) : events(out) {}
};

TEST(BacktestTest, SessionHooksAtTheirReplayTimesAndNoOrdersWhileClosed) {
    auto data = Data(kCloses);
    data->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<EarlyCalendar>(), false));
    std::vector<std::string> events;
    auto result =
        RunBacktest(data, std::make_unique<SessionBuyer>(events), Options());
    ASSERT_OK(result);
    // Bars close on the hour: 05:00 and 06:00 are in the session, 07:00 and
    // 08:00 after it.
    EXPECT_EQ(events, (std::vector<std::string>{
                          "open 1970-01-01T04:30:00.000Z",
                          "bar 1970-01-01T05:00:00.000Z bought",
                          "bar 1970-01-01T06:00:00.000Z bought",
                          "closing 1970-01-01T06:25:00.000Z",
                          "bar 1970-01-01T07:00:00.000Z refused",
                          "bar 1970-01-01T08:00:00.000Z refused"}));
    EXPECT_EQ(result->fills.size(), 2u);
}

// A market open from 07:30 to 08:30 UTC on 1970-01-01 only.
class LateCalendar : public types::TradingCalendar {
   public:
    std::optional<types::TradingDay> On(
        std::chrono::year_month_day date) const override {
        if (date != std::chrono::year_month_day{std::chrono::sys_days{}}) {
            return std::nullopt;
        }
        const auto open = Hour(7) + std::chrono::minutes(30);
        const auto close = Hour(8) + std::chrono::minutes(30);
        return types::TradingDay{open, open, close, close};
    }
    std::chrono::year_month_day DateAt(types::Timestamp t) const override {
        return std::chrono::year_month_day{
            std::chrono::floor<std::chrono::days>(t)};
    }
};

// The last bar closes at 08:00; the closing hook, at 08:25, is still before
// the backtest's end and must come.
TEST(BacktestTest, SessionHooksAfterTheLastEventStillCome) {
    auto data = Data(kCloses);
    data->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<LateCalendar>(), false));
    std::vector<std::string> events;
    auto options = Options();
    options.end = Hour(9);
    auto result =
        RunBacktest(data, std::make_unique<SessionBuyer>(events), options);
    ASSERT_OK(result);
    ASSERT_FALSE(events.empty());
    EXPECT_EQ(events.back(), "closing 1970-01-01T08:25:00.000Z");
}

class QuoteStrategy : public strategy::Strategy {
   public:
    std::string_view Name() const override { return "quotes"; }
    strategy::Requirements Needs() const override {
        strategy::Requirements r;
        r.symbols = {kSymbol};
        r.quotes = true;
        return r;
    }
};

class MonthlyStrategy : public QuoteStrategy {
   public:
    strategy::Requirements Needs() const override {
        strategy::Requirements r;
        r.symbols = {kSymbol};
        r.bar_timeframes = {Timeframe::kMo1};
        return r;
    }
};

TEST(BacktestTest, RejectsCalendarTimeframes) {
    auto monthly = RunBacktest(Data(kCloses),
                               std::make_unique<MonthlyStrategy>(), Options());
    ASSERT_FALSE(monthly);
    EXPECT_EQ(monthly.error().category, ErrorCategory::kUnsupported);
}

std::shared_ptr<ReplayDataSource> QuoteData() {
    auto data = Data(kCloses);
    data->AddQuotes(kSymbol, {QuoteAt(10, "99", "101"),
                              QuoteAt(20, "199", "201"),
                              QuoteAt(30, "299", "301")});
    return data;
}

// Wants quotes and a timer every 5 minutes, and records both by minute.
class TimedQuotes : public QuoteStrategy {
   public:
    explicit TimedQuotes(std::vector<std::string>& out) : events(out) {}
    strategy::Requirements Needs() const override {
        auto r = QuoteStrategy::Needs();
        r.timer_interval = std::chrono::minutes(5);
        return r;
    }
    void OnQuote(strategy::Context& context, const types::Quote&) override {
        events.push_back("quote " + Minute(context.Now()));
    }
    void OnTimer(strategy::Context& context) override {
        events.push_back("timer " + Minute(context.Now()));
    }
    static std::string Minute(types::Timestamp t) {
        return std::to_string(
            std::chrono::duration_cast<std::chrono::minutes>(t - Hour(0))
                .count());
    }
    std::vector<std::string>& events;
};

TEST(BacktestTest, TimerTicksAtTheirReplayTimesBetweenQuotes) {
    auto options = Options();
    options.start = Hour(0);
    options.end = Hour(0) + std::chrono::minutes(40);
    std::vector<std::string> events;
    ASSERT_OK(RunBacktest(QuoteData(), std::make_unique<TimedQuotes>(events),
                          options));
    // A tick due at a quote's time comes just before it, as in Run(); none
    // at the end itself.
    EXPECT_EQ(events,
              (std::vector<std::string>{
                  "timer 5", "timer 10", "quote 10", "timer 15", "timer 20",
                  "quote 20", "timer 25", "timer 30", "quote 30", "timer 35"}));
}

// Wants quotes, and hourly bars too if `with_bars`. Records every bar and quote
// it is handed as a (kind, time) pair, where a bar's time is when it closed,
// and buys 1 unit at market on the second one.
class RecordingBuyer : public strategy::Strategy {
   public:
    using Event = std::pair<const char*, types::Timestamp>;
    // `events` outlives the strategy, which RunBacktest destroys.
    explicit RecordingBuyer(std::vector<Event>& events, bool with_bars = false)
        : events(events), with_bars(with_bars) {}
    std::string_view Name() const override { return "recording-buyer"; }
    strategy::Requirements Needs() const override {
        strategy::Requirements r;
        r.symbols = {kSymbol};
        r.quotes = true;
        if (with_bars) {
            r.bar_timeframes = {Timeframe::kH1};
        }
        return r;
    }
    void OnBar(strategy::Context& ctx, const types::Symbol&,
               types::Timeframe timeframe, const types::Bar& bar) override {
        Record(ctx, "bar", bar.open_time + *types::FixedDuration(timeframe));
    }
    void OnQuote(strategy::Context& ctx, const types::Quote& quote) override {
        Record(ctx, "quote", quote.received_time);
    }
    std::vector<Event>& events;
    bool with_bars;

   private:
    void Record(strategy::Context& ctx, const char* kind,
                types::Timestamp time) {
        events.emplace_back(kind, time);
        if (events.size() == 2) {
            types::OrderRequest order;
            order.symbol = kSymbol;
            order.quantity = D("1");
            (void)ctx.Venue().PlaceOrder(order);
        }
    }
};

// Rests a buy limit at 99 on the first quote it sees.
// Hourly bars with their own open, high, low and close.
std::shared_ptr<ReplayDataSource> OhlcData(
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
    data->SetSymbolInfo({kSymbol, D("0.01"), D("0.00000001"), D("0.0001"), {}});
    return data;
}

// Places `orders` on the first bar it sees (hour 4's, closing at 05:00);
// with `protect`, a sell-stop at that price once its buy fills.
class BarOrders : public strategy::Strategy {
   public:
    BarOrders(std::vector<types::OrderRequest> orders,
              std::optional<const char*> protect = std::nullopt,
              std::vector<Timeframe> timeframes = {Timeframe::kH1},
              std::shared_ptr<std::vector<Timeframe>> seen = nullptr)
        : mOrders(std::move(orders)),
          mProtect(protect),
          mTimeframes(std::move(timeframes)),
          mSeen(std::move(seen)) {}
    std::string_view Name() const override { return "bar-orders"; }
    strategy::Requirements Needs() const override {
        strategy::Requirements r;
        r.symbols = {kSymbol};
        r.bar_timeframes = mTimeframes;
        r.warmup_bars = 1;
        return r;
    }
    void OnBar(strategy::Context& ctx, const types::Symbol&,
               Timeframe timeframe, const types::Bar&) override {
        if (mSeen) {
            mSeen->push_back(timeframe);
        }
        for (const auto& order : mOrders) {
            EXPECT_TRUE(ctx.Venue().PlaceOrder(order).has_value());
        }
        mOrders.clear();
    }
    void OnFill(strategy::Context& ctx, const types::Fill& fill) override {
        if (mProtect && fill.side == types::Side::kBuy) {
            types::OrderRequest stop;
            stop.symbol = kSymbol;
            stop.side = types::Side::kSell;
            stop.type = types::OrderType::kStop;
            stop.quantity = fill.quantity;
            stop.stop_price = D(*mProtect);
            EXPECT_TRUE(ctx.Venue().PlaceOrder(stop).has_value());
            mProtect.reset();
        }
    }

   private:
    std::vector<types::OrderRequest> mOrders;
    std::optional<const char*> mProtect;
    std::vector<Timeframe> mTimeframes;
    std::shared_ptr<std::vector<Timeframe>> mSeen;  // each bar's timeframe
};

types::OrderRequest Stop(types::Side side, const char* price) {
    types::OrderRequest r;
    r.symbol = kSymbol;
    r.side = side;
    r.type = types::OrderType::kStop;
    r.quantity = D("1");
    r.stop_price = D(price);
    return r;
}

types::OrderRequest LimitBuy(const char* price) {
    types::OrderRequest r;
    r.symbol = kSymbol;
    r.side = types::Side::kBuy;
    r.type = types::OrderType::kLimit;
    r.quantity = D("1");
    r.limit_price = D(price);
    return r;
}

// Hours 0-4 are flat at 10; hour 5's bar is `bar` (the one walked after the
// orders are placed at 05:00).
std::vector<std::array<const char*, 4>> WithBar5(
    std::array<const char*, 4> bar) {
    std::vector<std::array<const char*, 4>> bars(5, {"10", "10", "10", "10"});
    bars.push_back(bar);
    bars.push_back({"12", "12", "12", "12"});
    return bars;
}

// Without recorded quotes the venue walks each bar: open, the extreme nearer
// the open, the other extreme, close, stopping at every resting order's
// price. A stop inside the bar fills at its own price, not at the close.
TEST(BacktestTest, AStopInsideABarFillsAtItsPrice) {
    // 10 -> 9 (the nearer extreme) -> 20 -> 12: the buy-stop at 15 is
    // crossed on the way up, though the bar closes below it.
    auto result = RunBacktest(
        OhlcData(WithBar5({"10", "20", "9", "12"})),
        std::make_unique<BarOrders>(std::vector{Stop(types::Side::kBuy, "15")}),
        Options());
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].price, D("15"));
    // At the start of its leg: the second third of hour 5.
    EXPECT_EQ(result->fills[0].time, Hour(5) + std::chrono::minutes(20));
}

TEST(BacktestTest, AGapThroughAStopFillsAtTheOpen) {
    auto result = RunBacktest(
        OhlcData(WithBar5({"18", "20", "17", "19"})),
        std::make_unique<BarOrders>(std::vector{Stop(types::Side::kBuy, "15")}),
        Options());
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].price, D("18"));
    EXPECT_EQ(result->fills[0].time, Hour(5));
}

TEST(BacktestTest, AStopPlacedOnAFillTradesInTheRestOfTheBar) {
    // Entry at 15 on the way up to 20, then the protective stop at 14 on the
    // way down to 12, all in hour 5.
    auto result =
        RunBacktest(OhlcData(WithBar5({"10", "20", "9", "12"})),
                    std::make_unique<BarOrders>(
                        std::vector{Stop(types::Side::kBuy, "15")}, "14"),
                    Options());
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 2u);
    EXPECT_EQ(result->fills[0].side, types::Side::kBuy);
    EXPECT_EQ(result->fills[0].price, D("15"));
    EXPECT_EQ(result->fills[1].side, types::Side::kSell);
    EXPECT_EQ(result->fills[1].price, D("14"));
    EXPECT_EQ(result->fills[1].time, Hour(5) + std::chrono::minutes(40));
}

// The walk uses each symbol's finest series that has bars: a strategy asking
// for 30-minute bars it does not get still trades on the hourly ones.
TEST(BacktestTest, ASymbolWithoutTheFinestSeriesWalksItsCoarserOne) {
    auto result = RunBacktest(
        OhlcData(WithBar5({"10", "20", "9", "12"})),
        std::make_unique<BarOrders>(
            std::vector{Stop(types::Side::kBuy, "15")}, std::nullopt,
            std::vector{Timeframe::kM30, Timeframe::kH1}),
        Options());
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].price, D("15"));
}

// Half-hour bars for hour 5 only: up to 20 first, then down to 5.
std::shared_ptr<ReplayDataSource> WithHalfHours() {
    // Hour 5 as one bar is 10, 20, 5, 12: the walk guesses the low (nearer
    // the open) came first.
    auto data = OhlcData(WithBar5({"10", "20", "5", "12"}));
    types::Bar up;
    up.open_time = Hour(5);
    up.open = up.low = D("10");
    up.high = D("20");
    up.close = D("18");
    types::Bar down;
    down.open_time = Hour(5) + std::chrono::minutes(30);
    down.open = down.high = D("18");
    down.low = D("5");
    down.close = D("12");
    data->AddBars(kSymbol, Timeframe::kM30, {up, down});
    return data;
}

// The guess, low first: the buy-stop at 15 fills on the way up from 5, and
// the bar closes at 12, above the protective stop at 8.
TEST(BacktestTest, WithoutAFillTimeframeTheWalkGuessesTheOrder) {
    auto result =
        RunBacktest(WithHalfHours(),
                    std::make_unique<BarOrders>(
                        std::vector{Stop(types::Side::kBuy, "15")}, "8"),
                    Options());
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].price, D("15"));
    EXPECT_EQ(result->fill_bars_replayed, 0u);
}

// The half-hour bars show the high came first: bought at 15 in the first
// half hour, stopped out at 8 in the second. The strategy still sees only
// its hourly bars, and hours 4 and 6, without half-hour bars, are walked
// whole.
TEST(BacktestTest, AFillTimeframeWalksTheRecordedPath) {
    auto options = Options();
    options.fill_timeframe = Timeframe::kM30;
    auto seen = std::make_shared<std::vector<Timeframe>>();
    auto result = RunBacktest(
        WithHalfHours(),
        std::make_unique<BarOrders>(std::vector{Stop(types::Side::kBuy, "15")},
                                    "8", std::vector{Timeframe::kH1}, seen),
        options);
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 2u);
    EXPECT_EQ(result->fills[0].side, types::Side::kBuy);
    EXPECT_EQ(result->fills[0].price, D("15"));
    EXPECT_LT(result->fills[0].time, Hour(5) + std::chrono::minutes(30));
    EXPECT_EQ(result->fills[1].side, types::Side::kSell);
    EXPECT_EQ(result->fills[1].price, D("8"));
    EXPECT_GE(result->fills[1].time, Hour(5) + std::chrono::minutes(30));
    EXPECT_EQ(result->bars_replayed, 3u);  // hours 4, 5 and 6
    EXPECT_EQ(result->fill_bars_replayed, 2u);
    EXPECT_EQ(result->bars_walked_without_fill_bars, 2u);
    EXPECT_EQ(*seen, std::vector<Timeframe>(3, Timeframe::kH1));
}

// A fill timeframe the strategy takes itself changes nothing.
TEST(BacktestTest, AFillTimeframeTheStrategyTakesIsItsOwn) {
    auto options = Options();
    options.fill_timeframe = Timeframe::kH1;
    auto result =
        RunBacktest(WithHalfHours(),
                    std::make_unique<BarOrders>(
                        std::vector{Stop(types::Side::kBuy, "15")}, "8"),
                    options);
    ASSERT_OK(result);
    EXPECT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fill_bars_replayed, 0u);
    EXPECT_EQ(result->bars_walked_without_fill_bars, 0u);
}

TEST(BacktestTest, RejectsACoarserFillTimeframeOrOneWithQuotes) {
    auto options = Options();
    options.fill_timeframe = Timeframe::kH4;
    auto coarser = RunBacktest(
        WithHalfHours(),
        std::make_unique<BarOrders>(std::vector<types::OrderRequest>{}),
        options);
    ASSERT_FALSE(coarser);
    EXPECT_EQ(coarser.error().category, ErrorCategory::kInvalidArgument);
    options.fill_timeframe = Timeframe::kM1;
    auto quotes =
        RunBacktest(Data(kCloses), std::make_unique<QuoteStrategy>(), options);
    ASSERT_FALSE(quotes);
    EXPECT_EQ(quotes.error().category, ErrorCategory::kInvalidArgument);
}

constexpr const char* kOther = "ETH/USD";

types::Bar Ohlc(types::Timestamp open_time, std::array<const char*, 4> p) {
    types::Bar bar;
    bar.open_time = open_time;
    bar.open = D(p[0]);
    bar.high = D(p[1]);
    bar.low = D(p[2]);
    bar.close = D(p[3]);
    return bar;
}

types::Bar ValidOhlc(types::Timestamp open_time, const char* o, const char* c,
                     const char* extra = nullptr) {
    types::Bar bar;
    bar.open_time = open_time;
    bar.open = D(o);
    bar.close = D(c);
    bar.high = std::max(bar.open, bar.close);
    bar.low = std::min(bar.open, bar.close);
    if (extra && *extra != '\0') {
        const auto p = D(extra);
        bar.high = std::max(bar.high, p);
        bar.low = std::min(bar.low, p);
    }
    return bar;
}

// BTC/USD and ETH/USD hourly, hours 0-6: flat at 10 and 100 but for hour 5,
// whose bars are `btc5` and `eth5`. With `quarters`, 15-minute bars for hours
// 5 and 6 too: the first two quarters of hour 5 end at `btc_at_0515` / `14`
// and `eth_at_0515` / `95`, and the third quarter opens at `17` / `92` so an
// order filling at 05:30's close (`14` / `95`) is distinct from 05:30's next
// open (`17` / `92`).
std::shared_ptr<ReplayDataSource> PairData(std::array<const char*, 4> btc5,
                                           std::array<const char*, 4> eth5,
                                           bool quarters = false,
                                           const char* btc_at_0515 = "12",
                                           const char* eth_at_0515 = "97",
                                           const char* btc_spike_0515 = "") {
    auto data = std::make_shared<ReplayDataSource>();
    for (const auto& [symbol, flat, bar5, q1, q2_end, q3_open] :
         {std::tuple{kSymbol, "10", btc5, btc_at_0515, "14", "17"},
          std::tuple{kOther, "100", eth5, eth_at_0515, "95", "92"}}) {
        std::vector<types::Bar> hours;
        for (int h = 0; h <= 6; ++h) {
            hours.push_back(h == 5 ? Ohlc(Hour(5), bar5)
                                   : Ohlc(Hour(h), {flat, flat, flat, flat}));
        }
        data->AddBars(symbol, Timeframe::kH1, std::move(hours));
        if (quarters) {
            const auto q = std::chrono::minutes(15);
            const char* spike = symbol == kSymbol ? btc_spike_0515 : "";
            data->AddBars(
                symbol, Timeframe::kM15,
                {ValidOhlc(Hour(5), bar5[0], q1),
                 ValidOhlc(Hour(5) + q, q1, q2_end, spike),
                 ValidOhlc(Hour(5) + q * 2, q3_open, bar5[3]),
                 ValidOhlc(Hour(5) + q * 3, bar5[3], bar5[3]),
                 ValidOhlc(Hour(6), bar5[3], bar5[3]),
                 ValidOhlc(Hour(6) + q, bar5[3], bar5[3]),
                 ValidOhlc(Hour(6) + q * 2, bar5[3], bar5[3]),
                 ValidOhlc(Hour(6) + q * 3, bar5[3], bar5[3])});
        }
        data->SetSymbolInfo(
            {symbol, D("0.01"), D("0.00000001"), D("0.0001"), {}});
    }
    return data;
}

// Trades both symbols: on the first close it sees for both (hour 4's, at
// 05:00), places `first`; when a sell fills, `then`; records any order updates.
class PairOrders : public strategy::Strategy {
   public:
    PairOrders(std::vector<types::OrderRequest> first,
               std::vector<types::OrderRequest> then = {},
               std::vector<types::OrderStatus>* updates = nullptr)
        : mFirst(std::move(first)),
          mThen(std::move(then)),
          mUpdates(updates) {}
    std::string_view Name() const override { return "pair-orders"; }
    strategy::Requirements Needs() const override {
        strategy::Requirements r;
        r.symbols = {kSymbol, kOther};
        r.bar_timeframes = {Timeframe::kH1};
        r.warmup_bars = 1;
        return r;
    }
    void OnBar(strategy::Context& ctx, const types::Symbol& symbol, Timeframe,
               const types::Bar&) override {
        if (symbol != kOther) {
            return;  // ETH/USD's bar comes second
        }
        for (const auto& order : mFirst) {
            EXPECT_TRUE(ctx.Venue().PlaceOrder(order).has_value());
        }
        mFirst.clear();
    }
    void OnFill(strategy::Context& ctx, const types::Fill& fill) override {
        if (fill.side != types::Side::kSell) {
            return;
        }
        for (const auto& order : mThen) {
            EXPECT_TRUE(ctx.Venue().PlaceOrder(order).has_value());
        }
        mThen.clear();
    }
    void OnOrderUpdate(strategy::Context&,
                       const types::OrderStatus& status) override {
        if (mUpdates) {
            mUpdates->push_back(status);
        }
    }

   private:
    std::vector<types::OrderRequest> mFirst;
    std::vector<types::OrderRequest> mThen;
    std::vector<types::OrderStatus>* mUpdates;
};

types::OrderRequest Market(const char* symbol, types::Side side) {
    types::OrderRequest r;
    r.symbol = symbol;
    r.side = side;
    r.quantity = D("1");
    return r;
}

BacktestOptions PairOptions() {
    auto o = Options();
    o.paper.initial_balances = {{"USD", D("10000")}, {"ETH", D("1")}};
    return o;
}

const types::Fill* FillOf(const backtest::BacktestResult& result,
                          const char* symbol) {
    for (const auto& fill : result.fills) {
        if (fill.symbol == symbol) {
            return &fill;
        }
    }
    return nullptr;
}

// A buy placed when another symbol's sell fills at the open meets its own
// symbol at that open too, though that symbol comes first: the bars are
// walked side by side, not BTC/USD's whole hour before ETH/USD's.
TEST(BacktestTest, AnOrderPlacedOnAnotherSymbolsFillMeetsItsOwnAtThatTime) {
    auto result = RunBacktest(
        PairData({"11", "15", "11", "14"}, {"101", "101", "90", "95"}),
        std::make_unique<PairOrders>(
            std::vector{Market(kOther, types::Side::kSell)},
            std::vector{Market(kSymbol, types::Side::kBuy)}),
        PairOptions());
    ASSERT_OK(result);
    const auto* sell = FillOf(*result, kOther);
    const auto* buy = FillOf(*result, kSymbol);
    ASSERT_NE(sell, nullptr);
    ASSERT_NE(buy, nullptr);
    EXPECT_EQ(sell->price, D("101"));
    EXPECT_EQ(buy->price, D("11"));  // hour 5's open, not its close of 14
    EXPECT_EQ(buy->time, Hour(5));
}

// An order due on the hour meets the price on the hour (hour 5's close), not
// the open of the hour before, for every symbol and not only the first.
TEST(BacktestTest, AnOrderDueOnTheHourFillsAtThatHoursPrice) {
    auto options = PairOptions();
    options.paper.order_latency = std::chrono::hours(1);
    auto result = RunBacktest(
        PairData({"11", "15", "11", "14"}, {"101", "101", "90", "95"}),
        std::make_unique<PairOrders>(
            std::vector{Market(kSymbol, types::Side::kBuy),
                        Market(kOther, types::Side::kBuy)}),
        options);
    ASSERT_OK(result);
    const auto* btc = FillOf(*result, kSymbol);
    const auto* eth = FillOf(*result, kOther);
    ASSERT_NE(btc, nullptr);
    ASSERT_NE(eth, nullptr);
    EXPECT_EQ(btc->price, D("14"));
    EXPECT_EQ(eth->price, D("95"));
    EXPECT_EQ(eth->time, Hour(6));
}

// A fill delay holds the orders placed on the close (the ETH/USD sell) and
// fills them at the price 30 min later (05:30); the buy placed on that fill
// is neither held again to 06:00 nor deferred to the next quarter's open
// (17): both trade immediately at 05:30's close (95 and 14).
TEST(BacktestTest, AFillDelayHoldsTheClosesOrdersOnceAndThoseAfterNotAgain) {
    auto options = PairOptions();
    options.fill_timeframe = Timeframe::kM15;
    options.fill_delay = std::chrono::minutes(30);
    auto result = RunBacktest(
        PairData({"11", "17", "11", "14"}, {"101", "101", "90", "95"},
                 /*quarters=*/true),
        std::make_unique<PairOrders>(
            std::vector{Market(kOther, types::Side::kSell)},
            std::vector{Market(kSymbol, types::Side::kBuy)}),
        options);
    ASSERT_OK(result);
    const auto* sell = FillOf(*result, kOther);
    const auto* buy = FillOf(*result, kSymbol);
    ASSERT_NE(sell, nullptr);
    ASSERT_NE(buy, nullptr);
    EXPECT_EQ(sell->price, D("95"));
    EXPECT_EQ(sell->time, Hour(5) + std::chrono::minutes(30));
    EXPECT_EQ(buy->price, D("14"));
    EXPECT_EQ(buy->time, Hour(5) + std::chrono::minutes(30));
}

// One quarter-hour of 15-minute bars: the price at 05:15.
TEST(BacktestTest, AQuarterHourFillDelayFillsAtTheFirstQuartersClose) {
    auto options = PairOptions();
    options.fill_timeframe = Timeframe::kM15;
    options.fill_delay = std::chrono::minutes(15);
    auto result = RunBacktest(
        PairData({"11", "17", "11", "14"}, {"101", "101", "90", "95"},
                 /*quarters=*/true, "12", "97"),
        std::make_unique<PairOrders>(
            std::vector{Market(kSymbol, types::Side::kBuy)}),
        options);
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].price, D("12"));
    EXPECT_EQ(result->fills[0].time, Hour(5) + std::chrono::minutes(15));
}

// An immediate-or-cancel or fill-or-kill order placed on the close is held
// too, and decided against the price when the delay is up (05:30, 14): not
// the close it was placed on, nor the price before 05:30 (16); one whose
// limit is not met there expires and pushes OnOrderUpdate(kExpired).
TEST(BacktestTest, AFillDelayHoldsAnImmediateOrCancelOrder) {
    auto options = PairOptions();
    options.fill_timeframe = Timeframe::kM15;
    options.fill_delay = std::chrono::minutes(30);
    for (const auto tif :
         {types::TimeInForce::kIoc, types::TimeInForce::kFok}) {
        auto mkt = Market(kSymbol, types::Side::kBuy);
        mkt.time_in_force = tif;
        auto filled = RunBacktest(
            PairData({"11", "17", "11", "14"}, {"101", "101", "90", "95"},
                     /*quarters=*/true, "12", "97", "16"),
            std::make_unique<PairOrders>(std::vector{mkt}), options);
        ASSERT_OK(filled);
        ASSERT_EQ(filled->fills.size(), 1u);
        EXPECT_EQ(filled->fills[0].price, D("14"));
        EXPECT_EQ(filled->fills[0].time, Hour(5) + std::chrono::minutes(30));

        auto lim = LimitBuy("13");  // fillable at 05:00/05:15, not at 14
        lim.time_in_force = tif;
        std::vector<types::OrderStatus> updates;
        auto expired = RunBacktest(
            PairData({"11", "17", "11", "14"}, {"101", "101", "90", "95"},
                     /*quarters=*/true, "12", "97"),
            std::make_unique<PairOrders>(std::vector{lim},
                                         std::vector<types::OrderRequest>{},
                                         &updates),
            options);
        ASSERT_OK(expired);
        EXPECT_TRUE(expired->fills.empty());
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_EQ(updates[0].state, types::OrderState::kExpired);
        EXPECT_EQ(updates[0].updated_time, Hour(5) + std::chrono::minutes(30));
    }
}

// Bars of two timeframes closing together reach the strategy finer first,
// whatever order it asks for them in, so an order placed on the coarser
// bar's 06:00 close fills at hour 6's open (12), not inside hour 5 (10).
TEST(BacktestTest, AtACommonCloseTheFinerTimeframesBarComesFirst) {
    class CoarserBuyer : public strategy::Strategy {
       public:
        explicit CoarserBuyer(std::vector<Timeframe>& out) : seen(out) {}
        std::string_view Name() const override { return "coarser-buyer"; }
        strategy::Requirements Needs() const override {
            strategy::Requirements r;
            r.symbols = {kSymbol};
            r.bar_timeframes = {Timeframe::kH2, Timeframe::kH1};
            r.warmup_bars = 1;
            return r;
        }
        void OnBar(strategy::Context& ctx, const types::Symbol&,
                   Timeframe tf, const types::Bar&) override {
            seen.push_back(tf);
            if (tf == Timeframe::kH2 && !bought) {
                bought = true;
                EXPECT_TRUE(ctx.Venue()
                                .PlaceOrder(Market(kSymbol, types::Side::kBuy))
                                .has_value());
            }
        }
        std::vector<Timeframe>& seen;
        bool bought = false;
    };

    auto data = OhlcData(WithBar5({"10", "20", "9", "12"}));
    data->AddBars(kSymbol, Timeframe::kH2,
                  {Ohlc(Hour(2), {"10", "10", "10", "10"}),
                   Ohlc(Hour(4), {"10", "20", "9", "12"}),
                   Ohlc(Hour(6), {"12", "12", "12", "12"})});
    std::vector<Timeframe> seen;
    auto result =
        RunBacktest(data, std::make_unique<CoarserBuyer>(seen), Options());
    ASSERT_OK(result);
    // Hour 4 (05:00); hour 5, then hours 4-5 (06:00); hour 6 (07:00); hours
    // 6-7 (08:00).
    EXPECT_EQ(seen, (std::vector{Timeframe::kH1, Timeframe::kH1, Timeframe::kH2,
                                 Timeframe::kH1, Timeframe::kH2}));
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].price, D("12"));
    EXPECT_EQ(result->fills[0].time, Hour(6));
}

TEST(BacktestTest, RejectsInvalidFillDelayOptions) {
    const auto run = [](BacktestOptions options,
                        std::shared_ptr<ReplayDataSource> d = nullptr) {
        if (!d) {
            d = PairData({"11", "15", "11", "14"}, {"101", "101", "90", "95"});
        }
        return RunBacktest(
            d, std::make_unique<PairOrders>(std::vector<types::OrderRequest>{}),
            options);
    };
    const auto expect_invalid = [&](const BacktestOptions& o) {
        auto r = run(o);
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().category, ErrorCategory::kInvalidArgument);
    };
    auto options = PairOptions();
    options.fill_delay = std::chrono::minutes(-15);
    expect_invalid(options);

    options.fill_delay = std::chrono::minutes(30);
    expect_invalid(options);  // no fill timeframe

    options.fill_timeframe = Timeframe::kM30;
    options.fill_delay = std::chrono::minutes(45);
    expect_invalid(options);

    options.fill_delay = std::chrono::hours(1);  // not shorter than 1h
    expect_invalid(options);

    options.fill_delay = std::chrono::minutes(30);
    options.fill_at_close = true;
    expect_invalid(options);

    // Daily strategy on a market that closes: orders wait for OnSessionOpen,
    // so a fill delay is refused rather than silently ignored.
    class DailyStrategy : public strategy::Strategy {
       public:
        std::string_view Name() const override { return "daily"; }
        strategy::Requirements Needs() const override {
            strategy::Requirements r;
            r.symbols = {kSymbol};
            r.bar_timeframes = {Timeframe::kD1};
            return r;
        }
    };
    auto equity = Data(kCloses);
    equity->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), false));
    BacktestOptions daily_opts = Options();
    daily_opts.fill_timeframe = Timeframe::kH1;
    daily_opts.fill_delay = std::chrono::hours(1);
    auto daily =
        RunBacktest(equity, std::make_unique<DailyStrategy>(), daily_opts);
    ASSERT_FALSE(daily);
    EXPECT_EQ(daily.error().category, ErrorCategory::kInvalidArgument);
}

// Buying a second symbol during the walk after its price halved must not
// value the new balance at its old mark before its bar's mark is observed.
TEST(BacktestTest, SimultaneousFillsDoNotCreateAPhantomSummaryDrawdown) {
    auto options = PairOptions();
    options.end = Hour(6);
    options.paper.initial_balances = {{"USD", D("10000")}};
    auto buy_eth = Market(kOther, types::Side::kBuy);
    buy_eth.quantity = D("80");  // 80 * 50 = 4,000 USD; at old 100 -> +4,000!
    auto result = RunBacktest(
        PairData({"10", "10", "10", "10"}, {"50", "50", "50", "50"}),
        std::make_unique<PairOrders>(std::vector{buy_eth}), options);
    ASSERT_OK(result);
    ASSERT_OK(result->summary);
    EXPECT_EQ(result->summary->start_equity, D("10000"));
    EXPECT_EQ(result->summary->end_equity, D("10000"));
    EXPECT_EQ(result->summary->max_drawdown, D("0"));
}

// When one symbol lacks fill-timeframe bars (or ends them early), its
// fallback walk runs at its real intra-bar timestamps alongside the other
// symbol, and simultaneous close-only fallbacks drain side by side.
TEST(BacktestTest, ASymbolWithoutFillBarsWalksInStepWithTheOthers) {
    auto data = PairData({"11", "17", "11", "14"}, {"101", "105", "90", "95"},
                         /*quarters=*/true);
    // Drop ETH/USD's 15m bars so Hour 5 falls back to walking its 1h bar:
    // 101 (05:00) -> 105 (05:20) -> 90 (05:40) -> 95 (06:00).
    data->AddBars(kOther, Timeframe::kM15, {});
    auto options = PairOptions();
    options.end = Hour(6);
    options.fill_timeframe = Timeframe::kM15;
    options.fill_delay = std::chrono::minutes(30);
    auto result = RunBacktest(
        data,
        std::make_unique<PairOrders>(
            std::vector{Market(kOther, types::Side::kSell)},
            std::vector{Market(kSymbol, types::Side::kBuy)}),
        options);
    ASSERT_OK(result);
    // Both symbols in hour 4 plus ETH/USD in hour 5 lack 15m bars.
    EXPECT_EQ(result->bars_walked_without_fill_bars, 3u);
    const auto* sell = FillOf(*result, kOther);
    const auto* buy = FillOf(*result, kSymbol);
    ASSERT_NE(sell, nullptr);
    ASSERT_NE(buy, nullptr);
    // First ETH/USD point at or after 05:30 is 90 at 05:40 (not 101 at 06:00).
    EXPECT_EQ(sell->price, D("90"));
    EXPECT_EQ(sell->time, Hour(5) + std::chrono::minutes(40));
    EXPECT_EQ(buy->time, Hour(5) + std::chrono::minutes(40));

    // Close-only fallback: both symbols have only the first quarter [05:00,
    // 05:15), so a 45m delay meets both symbols' 06:00 closes side by side.
    auto partial = PairData({"11", "17", "11", "14"},
                            {"101", "105", "90", "95"});
    partial->AddBars(kSymbol, Timeframe::kM15,
                     {ValidOhlc(Hour(5), "11", "12")});
    partial->AddBars(kOther, Timeframe::kM15,
                     {ValidOhlc(Hour(5), "101", "97")});
    options.fill_delay = std::chrono::minutes(45);
    auto closed = RunBacktest(
        partial,
        std::make_unique<PairOrders>(
            std::vector{Market(kOther, types::Side::kSell)},
            std::vector{Market(kSymbol, types::Side::kBuy)}),
        options);
    ASSERT_OK(closed);
    EXPECT_EQ(closed->bars_walked_without_fill_bars, 2u);
    ASSERT_NE(FillOf(*closed, kOther), nullptr);
    ASSERT_NE(FillOf(*closed, kSymbol), nullptr);
    EXPECT_EQ(FillOf(*closed, kOther)->price, D("95"));
    EXPECT_EQ(FillOf(*closed, kSymbol)->price, D("14"));
}

// A symbol falling back to walking its coarser bar must update its mark in
// intermediate fill-bar batches so a mid-bar fill is not valued at its old
// bar's close.
TEST(BacktestTest, FallbackWalkDoesNotCreateAPhantomSummaryDrawdown) {
    auto data = PairData({"10", "10", "10", "10"}, {"100", "100", "50", "60"},
                         /*quarters=*/true);
    data->AddBars(kOther, Timeframe::kM15, {});
    auto options = PairOptions();
    options.end = Hour(6);
    options.paper.initial_balances = {{"USD", D("10000")}};
    options.fill_timeframe = Timeframe::kM15;
    options.fill_delay = std::chrono::minutes(30);
    auto buy_eth = Market(kOther, types::Side::kBuy);
    buy_eth.quantity = D("80");  // fills at 05:40 at 50; 05:45 must not see 100
    auto result = RunBacktest(
        data, std::make_unique<PairOrders>(std::vector{buy_eth}), options);
    ASSERT_OK(result);
    ASSERT_OK(result->summary);
    EXPECT_GT(result->bars_walked_without_fill_bars, 0u);
    EXPECT_EQ(result->summary->start_equity, D("10000"));
    EXPECT_EQ(result->summary->end_equity, D("10800"));
    EXPECT_EQ(result->summary->max_drawdown, D("0"));
}

TEST(BacktestTest, ADroppedMiddleBarOnOneSymbolLeavesOrdersAndSummaryClean) {
    auto data = PairData({"10", "11", "10", "11"}, {"100", "100", "100", "100"});
    std::vector<types::Bar> btc_hours;
    for (int h : {0, 1, 2, 3, 4}) {
        btc_hours.push_back(Ohlc(Hour(h), {"10", "10", "10", "10"}));
    }
    btc_hours.push_back(Ohlc(Hour(5), {"10", "11", "10", "11"}));
    btc_hours.push_back(Ohlc(Hour(6), {"11", "12", "11", "12"}));
    data->AddBars(kSymbol, Timeframe::kH1, std::move(btc_hours));

    // Drop ETH/USD's hour-5 bar while keeping hours 0-4 (at 100) and giving
    // hour 6 a lower open (50) and higher close (60), so valuing the hour-6
    // fill at ETH's stale hour-4 mark (100) would create a phantom spike and
    // drawdown.
    std::vector<types::Bar> eth_hours;
    for (int h : {0, 1, 2, 3, 4}) {
        eth_hours.push_back(Ohlc(Hour(h), {"100", "100", "100", "100"}));
    }
    eth_hours.push_back(Ohlc(Hour(6), {"50", "60", "50", "60"}));
    data->AddBars(kOther, Timeframe::kH1, std::move(eth_hours));

    auto options = PairOptions();
    options.end = Hour(7);
    options.paper.initial_balances = {{"USD", D("10000")}};
    auto buy_btc = Market(kSymbol, types::Side::kBuy);
    buy_btc.quantity = D("10");  // fills at 05:00 @ 10; worth 120 from 06:00
    auto buy_eth = Market(kOther, types::Side::kBuy);
    buy_eth.quantity = D("80");  // fills at 06:00 @ 50; worth 4,800 at 07:00
    auto result = RunBacktest(
        data, std::make_unique<PairOrders>(std::vector{buy_btc, buy_eth}),
        options);
    ASSERT_OK(result);
    const auto* btc = FillOf(*result, kSymbol);
    const auto* eth = FillOf(*result, kOther);
    ASSERT_NE(btc, nullptr);
    ASSERT_NE(eth, nullptr);
    EXPECT_EQ(btc->time, Hour(5));
    EXPECT_EQ(btc->price, D("10"));
    EXPECT_EQ(eth->time, Hour(6));  // waited cleanly for ETH's next bar
    EXPECT_EQ(eth->price, D("50"));
    ASSERT_OK(result->summary);
    EXPECT_EQ(result->summary->start_equity, D("10000"));
    EXPECT_EQ(result->summary->end_equity, D("10820"));
    EXPECT_EQ(result->summary->max_drawdown, D("0"));
}

// A mid-leg fill on a later symbol that places a resting stop on an earlier
// symbol still triggers on the earlier symbol's same leg at its stop price.
TEST(BacktestTest, MidLegFillOnLaterSymbolTriggersStopOnEarlierSymbol) {
    types::OrderRequest eth_stop;
    eth_stop.symbol = kOther;
    eth_stop.side = types::Side::kSell;
    eth_stop.type = types::OrderType::kStop;
    eth_stop.quantity = D("1");
    eth_stop.stop_price = D("95");

    types::OrderRequest btc_stop;
    btc_stop.symbol = kSymbol;
    btc_stop.side = types::Side::kBuy;
    btc_stop.type = types::OrderType::kStop;
    btc_stop.quantity = D("1");
    btc_stop.stop_price = D("14");

    // Leg 0 at 05:00: BTC/USD walks 11 -> 17 (high nearer than low 4);
    // ETH/USD walks 101 -> 90 (low nearer than high 120).
    auto result = RunBacktest(
        PairData({"11", "17", "4", "14"}, {"101", "120", "90", "95"}),
        std::make_unique<PairOrders>(std::vector{eth_stop},
                                     std::vector{btc_stop}),
        PairOptions());
    ASSERT_OK(result);
    const auto* sell = FillOf(*result, kOther);
    const auto* buy = FillOf(*result, kSymbol);
    ASSERT_NE(sell, nullptr);
    ASSERT_NE(buy, nullptr);
    EXPECT_EQ(sell->price, D("95"));
    EXPECT_EQ(buy->price, D("14"));  // stop price on leg 0, not 17 at 05:20
    EXPECT_EQ(buy->time, Hour(5));
}

// On a market that closes, an intraday --fill-delay counts open-market time
// across sessions rather than wall-clock time while shut.
TEST(BacktestTest, IntradayFillDelayCountsOpenMarketHours) {
    class TwoDayCalendar : public types::TradingCalendar {
       public:
        std::optional<types::TradingDay> On(
            std::chrono::year_month_day date) const override {
            const std::chrono::sys_days d{date};
            if (d != std::chrono::sys_days{} &&
                d != std::chrono::sys_days{} + std::chrono::days(1)) {
                return std::nullopt;
            }
            const auto base = types::Timestamp{d};
            const auto open = base + std::chrono::hours(4) +
                              std::chrono::minutes(30);
            const auto close = base + std::chrono::hours(6) +
                               std::chrono::minutes(30);
            return types::TradingDay{open, open, close, close};
        }
        std::chrono::year_month_day DateAt(types::Timestamp t) const override {
            return std::chrono::year_month_day{
                std::chrono::floor<std::chrono::days>(t)};
        }
    };
    class SixClockBuyer : public strategy::Strategy {
       public:
        std::string_view Name() const override { return "six-buyer"; }
        strategy::Requirements Needs() const override {
            strategy::Requirements r;
            r.symbols = {kSymbol};
            r.bar_timeframes = {Timeframe::kH1};
            r.warmup_bars = 1;
            return r;
        }
        void OnBar(strategy::Context& ctx, const types::Symbol&, Timeframe,
                   const types::Bar& bar) override {
            if (bar.open_time == Hour(5)) {  // closes at 06:00 (30m left)
                auto ioc = Market(kSymbol, types::Side::kBuy);
                ioc.time_in_force = types::TimeInForce::kIoc;
                EXPECT_TRUE(ctx.Venue().PlaceOrder(ioc).has_value());
            }
        }
    };

    auto data = std::make_shared<ReplayDataSource>();
    data->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<TwoDayCalendar>(), false));
    data->SetSymbolInfo({kSymbol, D("0.01"), D("0.00000001"), D("0.0001"), {}});
    data->AddBars(kSymbol, Timeframe::kH1,
                  {BarAt(4, "10"), BarAt(5, "10"), BarAt(28, "20"),
                   BarAt(29, "20")});
    const auto q = std::chrono::minutes(15);
    data->AddBars(kSymbol, Timeframe::kM15,
                  {ValidOhlc(Hour(5) + q * 2, "10", "11"),
                   ValidOhlc(Hour(5) + q * 3, "11", "12"),
                   ValidOhlc(Hour(28) + q * 2, "20", "25"),
                   ValidOhlc(Hour(28) + q * 3, "25", "30")});
    auto options = Options();
    options.start = Hour(4);
    options.end = Hour(30);
    options.fill_timeframe = Timeframe::kM15;
    options.fill_delay = std::chrono::minutes(45);  // 30m Day 0 + 15m Day 1
    auto result =
        RunBacktest(data, std::make_unique<SixClockBuyer>(), options);
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].price, D("25"));
    EXPECT_EQ(result->fills[0].time, Hour(28) + std::chrono::minutes(45));
}

TEST(BacktestTest, ARestingLimitFillsWhenTheBarReachesIt) {
    // The low of 9 passes the buy limit at 9.5: filled at 9.5, as a maker.
    auto result = RunBacktest(
        OhlcData(WithBar5({"10", "11", "9", "10.5"})),
        std::make_unique<BarOrders>(std::vector{LimitBuy("9.5")}), Options());
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].price, D("9.5"));
    EXPECT_EQ(result->fills[0].liquidity, types::Liquidity::kMaker);
}

class RestingBuyer : public strategy::Strategy {
   public:
    std::string_view Name() const override { return "resting-buyer"; }
    strategy::Requirements Needs() const override {
        strategy::Requirements r;
        r.symbols = {kSymbol};
        r.quotes = true;
        return r;
    }
    void OnQuote(strategy::Context& ctx, const types::Quote&) override {
        if (placed) {
            return;
        }
        placed = true;
        types::OrderRequest order;
        order.symbol = kSymbol;
        order.type = types::OrderType::kLimit;
        order.quantity = D("1");
        order.limit_price = D("99");
        (void)ctx.Venue().PlaceOrder(order);
    }
    bool placed = false;
};

TEST(BacktestTest, TheLimitFillModelDecidesWhenARestingOrderFills) {
    auto data = [] {
        auto d = Data(kCloses);
        // The ask touches the limit at 0:20 and goes through it at 0:30.
        d->AddQuotes(kSymbol, {QuoteAt(10, "98.9", "101"),
                               QuoteAt(20, "98", "99"),
                               QuoteAt(30, "97", "98.9")});
        return d;
    };
    auto options = Options();
    options.start = Hour(0);
    options.end = Hour(1);

    auto optimistic = RunBacktest(data(), std::make_unique<RestingBuyer>(),
                                  options);
    ASSERT_OK(optimistic);
    ASSERT_EQ(optimistic->fills.size(), 1u);
    EXPECT_EQ(optimistic->fills[0].time, Hour(0) + std::chrono::minutes(20));

    options.paper.limit_fill_model = trading::LimitFillModel::kConservative;
    auto conservative = RunBacktest(data(), std::make_unique<RestingBuyer>(),
                                    options);
    ASSERT_OK(conservative);
    ASSERT_EQ(conservative->fills.size(), 1u);
    EXPECT_EQ(conservative->fills[0].time, Hour(0) + std::chrono::minutes(30));
    EXPECT_EQ(conservative->fills[0].price, D("99"));  // its limit, not 98.9
}

// Quotes at 0:30, 1:00 and 1:30; hour 0's bar closes at 1:00 and hour 1's at
// 2:00, so the 1:00 quote and hour 0's close land on the same instant.
std::shared_ptr<ReplayDataSource> MixedData() {
    auto data = Data(kCloses);
    data->AddQuotes(kSymbol, {QuoteAt(30, "99", "101"),
                              QuoteAt(60, "199", "201"),
                              QuoteAt(90, "299", "301")});
    return data;
}

TEST(BacktestTest, ReplaysStoredQuotesToAQuoteStrategy) {
    std::vector<RecordingBuyer::Event> events;
    auto strategy = std::make_unique<RecordingBuyer>(events);
    auto options = Options();
    options.start = Hour(0);
    options.end = Hour(1);
    auto result = RunBacktest(QuoteData(), std::move(strategy), options);
    ASSERT_OK(result);

    EXPECT_EQ(result->quotes_replayed, 3u);
    EXPECT_EQ(result->bars_replayed, 0u);
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[0].second, Hour(0) + std::chrono::minutes(10));
    // The market buy placed on the second quote fills at its recorded ask,
    // not at a bar close.
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].side, Side::kBuy);
    EXPECT_EQ(result->fills[0].price, D("201"));
    EXPECT_EQ(result->fills[0].time, Hour(0) + std::chrono::minutes(20));
}

TEST(BacktestTest, SummarizesAQuoteStrategyAtTheMid) {
    std::vector<RecordingBuyer::Event> events;
    auto options = Options();
    options.start = Hour(0);
    options.end = Hour(1);
    auto result = RunBacktest(QuoteData(), std::make_unique<RecordingBuyer>(events),
                              options);
    ASSERT_OK(result);
    ASSERT_OK(result->summary);
    ASSERT_EQ(result->fills.size(), 1u);
    const auto& last = result->summary->symbols.at(0);
    // The end equity is the venue's balances valued at the last quote's mid.
    types::Decimal want;
    for (const auto& balance : result->balances) {
        want += balance.asset == "USD" ? balance.total
                                       : balance.total * last.last_mark;
    }
    EXPECT_EQ(result->summary->end_equity, want);
    // What the fills made by the end is what trading added beyond holding,
    // before the fees.
    const auto& s = *result->summary;
    ASSERT_FALSE(s.markouts.empty());
    EXPECT_FALSE(s.markouts.back().horizon);
    EXPECT_EQ(s.markouts.back().fills, 1u);
    EXPECT_EQ(s.markouts.back().pnl, s.end_equity - s.hold_equity + s.fees);
}

TEST(BacktestTest, OnlyReplaysQuotesInTheRange) {
    std::vector<RecordingBuyer::Event> events;
    auto strategy = std::make_unique<RecordingBuyer>(events);
    auto options = Options();
    options.start = Hour(0) + std::chrono::minutes(15);
    options.end = Hour(0) + std::chrono::minutes(30);  // end is exclusive
    auto result = RunBacktest(QuoteData(), std::move(strategy), options);
    ASSERT_OK(result);
    EXPECT_EQ(result->quotes_replayed, 1u);
    EXPECT_EQ(events.size(), 1u);
    EXPECT_TRUE(result->fills.empty());
}

TEST(BacktestTest, ReplaysBarsAndQuotesInOneTimeline) {
    std::vector<RecordingBuyer::Event> events;
    auto strategy = std::make_unique<RecordingBuyer>(events, true);
    auto options = Options();
    options.start = Hour(0);
    options.end = Hour(2);
    auto result = RunBacktest(MixedData(), std::move(strategy), options);
    ASSERT_OK(result);
    EXPECT_EQ(result->bars_replayed, 2u);
    EXPECT_EQ(result->quotes_replayed, 3u);

    // The quote arriving at 1:00 is delivered before the bar that closes at
    // the same instant; everything else runs in arrival / close order.
    EXPECT_EQ(events, (std::vector<RecordingBuyer::Event>{
                        {"quote", Hour(0) + std::chrono::minutes(30)},
                        {"quote", Hour(1)},
                        {"bar", Hour(1)},  // hour 0's bar closes at 1:00 too
                        {"quote", Hour(0) + std::chrono::minutes(90)},
                        {"bar", Hour(2)},  // hour 1's bar closes at the end
                    }));
}

TEST(BacktestTest, FillsAMarketOrderAtTheQuoteTiedWithABarClose) {
    std::vector<RecordingBuyer::Event> events;
    auto strategy = std::make_unique<RecordingBuyer>(events, true);
    auto options = Options();
    options.start = Hour(0);
    options.end = Hour(2);
    auto result = RunBacktest(MixedData(), std::move(strategy), options);
    ASSERT_OK(result);

    // The buy placed on the 1:00 quote fills at its recorded ask (201), not at
    // hour 0's close (10), even though a bar closes at the same instant.
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].side, Side::kBuy);
    EXPECT_EQ(result->fills[0].price, D("201"));
    EXPECT_EQ(result->fills[0].time, Hour(1));
}

TEST(BacktestTest, RejectsAnEndThatIsNotAfterTheStart) {
    auto options = Options();
    options.end = options.start;
    auto result = RunBacktest(Data(kCloses), Sma(), options);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().category, ErrorCategory::kInvalidArgument);
}

TEST(LoadReplayDataTest, LoadsInfoAndBarsIncludingTheWarmup) {
    auto source = Data(kCloses);  // hours 0-7
    auto needs = Sma()->Needs();  // 4 warmup bars (slow period + 1)
    // Replaying from hour 6: the warmup reaches back to hour 1 at least.
    auto loaded = backtest::LoadReplayData(*source, needs, Hour(6), Hour(8));
    ASSERT_OK(loaded);
    EXPECT_TRUE((*loaded)->GetSymbolInfo(kSymbol).has_value());
    const auto& bars = (*loaded)->Series(kSymbol, Timeframe::kH1);
    ASSERT_FALSE(bars.empty());
    EXPECT_LE(bars.front().open_time, Hour(2));
    EXPECT_EQ(bars.back().open_time, Hour(7));
}

// The bars of a US stock market's regular sessions in 2024, of `timeframe`:
// daily ones at their day's midnight (UTC), and intraday ones from each
// session's open (`utc_hours` false, a short one last) or on whole UTC hours
// (true, as Databento stamps them).
std::vector<types::Bar> StockBars(Timeframe timeframe, bool utc_hours) {
    using namespace std::chrono;
    const types::MarketHours market(std::make_shared<types::UsEquityCalendar>(),
                                    false);
    const auto length = *types::FixedDuration(timeframe);
    std::vector<types::Bar> out;
    for (auto s =
             market.CurrentOrNext(types::Timestamp(sys_days(2024y / 1 / 1)));
         s && s->start < types::Timestamp(sys_days(2025y / 1 / 1));
         s = market.CurrentOrNext(s->end)) {
        auto t = s->start;
        if (timeframe == Timeframe::kD1) {
            t = floor<days>(t);
        } else if (utc_hours) {
            t = floor<hours>(t);
        }
        for (; t < s->end; t += length) {
            types::Bar bar;
            bar.open_time = t;
            bar.open = bar.high = bar.low = bar.close = D("10");
            bar.volume = D("1");
            out.push_back(bar);
            if (timeframe == Timeframe::kD1) {
                break;
            }
        }
    }
    return out;
}

// How many of the bars loaded for a backtest from `from` a run can see then
// (a bar once its whole length has passed), with a warm-up of `warmup`.
std::int64_t WarmupSeen(Timeframe timeframe, bool utc_hours, std::size_t warmup,
                        types::Timestamp from) {
    auto source = std::make_shared<ReplayDataSource>();
    source->AddBars(kSymbol, timeframe, StockBars(timeframe, utc_hours));
    source->SetSymbolInfo(
        {kSymbol, D("0.01"), D("0.00000001"), D("0.0001"), {}});
    source->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), false));
    strategy::Requirements needs;
    needs.symbols = {kSymbol};
    needs.bar_timeframes = {timeframe};
    needs.warmup_bars = warmup;
    auto loaded = backtest::LoadReplayData(
        *source, needs, from,
        types::Timestamp(
            std::chrono::sys_days(std::chrono::December / 31 / 2024)));
    EXPECT_TRUE(loaded.has_value());
    if (!loaded) {
        return 0;
    }
    const auto length = *types::FixedDuration(timeframe);
    return std::ranges::count_if(
        (*loaded)->Series(kSymbol, timeframe),
        [&](const types::Bar& b) { return b.open_time + length <= from; });
}

// A stock market has about 252 daily bars a year: the warm-up is counted
// in its sessions, not in days.
TEST(LoadReplayDataTest, CountsTheWarmupInTradingDaysOnAMarketThatCloses) {
    using namespace std::chrono;
    const types::Timestamp monday(sys_days(2024y / December / 2));
    EXPECT_EQ(WarmupSeen(Timeframe::kD1, false, 150, monday), 150);
    // After Monday's close, its bar (stamped at midnight) is not seen until
    // the next midnight.
    EXPECT_EQ(WarmupSeen(Timeframe::kD1, false, 150, monday + hours(22)), 150);
}

TEST(LoadReplayDataTest, CountsAnIntradayWarmupInTheBarsSeen) {
    using namespace std::chrono;
    const types::Timestamp monday(sys_days(2024y / December / 2));
    // At the 21:00 UTC close the session's short last bar (20:30) is not
    // seen until 21:30.
    EXPECT_EQ(WarmupSeen(Timeframe::kH1, false, 70, monday + hours(21)), 70);
    // Bars on whole hours: the session's first opens (14:00) before it does.
    EXPECT_EQ(WarmupSeen(Timeframe::kH1, true, 7, monday + hours(24)), 7);
    EXPECT_EQ(WarmupSeen(Timeframe::kH4, true, 10, monday + hours(24)), 10);
}

TEST(LoadReplayDataTest, OnlyLoadsBarsBeforeTheEnd) {
    auto loaded = backtest::LoadReplayData(*Data(kCloses), Sma()->Needs(),
                                           Hour(4), Hour(6));
    ASSERT_OK(loaded);
    EXPECT_EQ((*loaded)->Series(kSymbol, Timeframe::kH1).back().open_time,
              Hour(5));
}

TEST(LoadReplayDataTest, BarsOnlyNeedsADatabase) {
    ReplayDataSource source;
    backtest::StoredData stored;
    stored.bars_only = true;
    strategy::Requirements needs;
    needs.symbols = {"BTC/USD"};
    needs.bar_timeframes = {types::Timeframe::kH1};
    auto loaded =
        backtest::LoadReplayData(source, needs, types::FromEpochSeconds(0),
                                 types::FromEpochSeconds(3600), stored);
    ASSERT_FALSE(loaded);
    EXPECT_EQ(loaded.error().category, types::ErrorCategory::kInvalidArgument);
}

TEST(LoadReplayDataTest, ReportsWhatCannotBeLoaded) {
    auto data = Data(kCloses);
    auto backwards =
        backtest::LoadReplayData(*data, Sma()->Needs(), Hour(6), Hour(6));
    ASSERT_FALSE(backwards);
    EXPECT_EQ(backwards.error().category, ErrorCategory::kInvalidArgument);

    auto monthly = backtest::LoadReplayData(*data, MonthlyStrategy().Needs(),
                                            Hour(1), Hour(5));
    ASSERT_FALSE(monthly);
    EXPECT_EQ(monthly.error().category, ErrorCategory::kUnsupported);

    // No symbol info for the symbol: the source's own error comes through.
    auto bare = std::make_shared<ReplayDataSource>();
    auto missing =
        backtest::LoadReplayData(*bare, Sma()->Needs(), Hour(1), Hour(5));
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().category, ErrorCategory::kNotFound);
}

TEST(BacktestTest, SummaryMarkoutsSurviveReportLatencyLongerThanFiveMinutes) {
    auto data = std::make_shared<backtest::ReplayDataSource>();
    data->SetSymbolInfo(
        {"BTC/USD", D("0.01"), D("0.001"), D("0.001"), D("0")});
    std::vector<types::Quote> quotes;
    for (int sec = 0; sec <= 600; sec += 10) {
        types::Quote q;
        q.symbol = "BTC/USD";
        q.venue = "replay";
        q.seq = sec + 1;
        q.exchange_time = Hour(0) + std::chrono::seconds(sec);
        q.received_time = q.exchange_time.value();
        const types::Decimal mid = D("100") + types::Decimal(sec / 10, 0);
        q.bid = mid - D("0.5");
        q.ask = mid + D("0.5");
        q.last = mid;
        quotes.push_back(std::move(q));
    }
    data->AddQuotes("BTC/USD", std::move(quotes));

    std::vector<RecordingBuyer::Event> events;
    auto buyer = std::make_unique<RecordingBuyer>(events);
    auto options = Options();
    options.start = Hour(0);
    options.end = Hour(0) + std::chrono::minutes(11);
    // 7 minutes > 5-minute max markout horizon: RunBacktest syncs delayed fills
    // before pruning so the buy at t=10s still gets its 0s..5m markouts.
    options.paper.report_latency = std::chrono::minutes(7);

    auto result = RunBacktest(data, std::move(buyer), options);
    ASSERT_OK(result);
    ASSERT_OK(result->summary);
    ASSERT_EQ(result->fills.size(), 1u);
    ASSERT_EQ(result->summary->markouts.size(), 6u);
    for (std::size_t i = 0; i < 6; ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(result->summary->markouts[i].fills, 1u);
    }
}

}  // namespace

namespace {

TEST(ApplyFlagsTest, DropsBadBarsClampsWicksToTheBodyAndIgnoresMissing) {
    auto bars = Series({"10", "10", "10", "10", "10", "10", "10"});
    bars[0] = Ohlc(Hour(0), {"10", "15", "8", "12"});
    bars[3] = Ohlc(Hour(3), {"10", "40", "2", "12"});
    bars[3].volume = D("5");
    bars[4] = Ohlc(Hour(4), {"14", "50", "3", "9"});
    bars[4].volume = D("6");
    const std::vector<db::BarFlag> flags = {
        {Hour(1), Hour(3), db::BarFlag::Kind::kBad, "two bad hours"},
        {Hour(3), Hour(6), db::BarFlag::Kind::kWick, "three wicked hours"},
        {Hour(5), Hour(6), db::BarFlag::Kind::kBad, "bad wins over wick"},
        {Hour(6), Hour(7), db::BarFlag::Kind::kMissing, "a gap"},
    };
    EXPECT_EQ(backtest::ApplyFlags(bars, flags),
              (backtest::FlagCounts{3u, 2u}));
    ASSERT_EQ(bars.size(), 4u);
    EXPECT_EQ(bars[0].open_time, Hour(0));
    EXPECT_EQ(bars[0].high, D("15"));
    EXPECT_EQ(bars[0].low, D("8"));

    EXPECT_EQ(bars[1].open_time, Hour(3));
    EXPECT_EQ(bars[1].open, D("10"));
    EXPECT_EQ(bars[1].high, D("12"));
    EXPECT_EQ(bars[1].low, D("10"));
    EXPECT_EQ(bars[1].close, D("12"));
    EXPECT_EQ(bars[1].volume, D("5"));

    EXPECT_EQ(bars[2].open_time, Hour(4));
    EXPECT_EQ(bars[2].open, D("14"));
    EXPECT_EQ(bars[2].high, D("14"));
    EXPECT_EQ(bars[2].low, D("9"));
    EXPECT_EQ(bars[2].close, D("9"));
    EXPECT_EQ(bars[2].volume, D("6"));

    EXPECT_EQ(bars[3].open_time, Hour(6));  // a missing flag changes nothing
}

TEST(ApplyFlagsTest, WithoutFlagsEveryBarStays) {
    auto bars = Series({"1", "2"});
    EXPECT_EQ(backtest::ApplyFlags(bars, {}), (backtest::FlagCounts{0u, 0u}));
    EXPECT_EQ(bars.size(), 2u);
}

// Counts of the callbacks a CustomSlotStrategy received, held apart from it
// so a test can read them after RunBacktest has destroyed the strategy.
struct SlotCallbackCounts {
    int bars_seen = 0;
    int quotes_seen = 0;
    int fills_seen = 0;
    int timers_seen = 0;
};

class CustomSlotStrategy final : public strategy::Strategy {
   public:
    CustomSlotStrategy(std::string name, strategy::Requirements req)
        : mName(std::move(name)), mNeeds(std::move(req)) {}

    std::string_view Name() const override { return mName; }
    strategy::Requirements Needs() const override { return mNeeds; }

    void OnStart(strategy::Context& ctx) override {
        if (on_start) {
            on_start(ctx);
        }
    }
    void OnBar(strategy::Context& ctx, const types::Symbol& sym,
               types::Timeframe tf, const types::Bar& bar) override {
        ++seen->bars_seen;
        if (on_bar) {
            on_bar(ctx, sym, tf, bar);
        }
    }
    void OnQuote(strategy::Context& ctx, const types::Quote& q) override {
        ++seen->quotes_seen;
        if (on_quote) {
            on_quote(ctx, q);
        }
    }
    void OnFill(strategy::Context& ctx, const types::Fill& f) override {
        ++seen->fills_seen;
        if (on_fill) {
            on_fill(ctx, f);
        }
    }
    void OnTimer(strategy::Context& ctx) override {
        ++seen->timers_seen;
        if (on_timer) {
            on_timer(ctx);
        }
    }
    void OnStop(strategy::Context& ctx) override {
        if (on_stop) {
            on_stop(ctx);
        }
    }

    std::function<void(strategy::Context&)> on_start;
    std::function<void(strategy::Context&, const types::Symbol&,
                       types::Timeframe, const types::Bar&)>
        on_bar;
    std::function<void(strategy::Context&, const types::Quote&)> on_quote;
    std::function<void(strategy::Context&, const types::Fill&)> on_fill;
    std::function<void(strategy::Context&)> on_timer;
    std::function<void(strategy::Context&)> on_stop;
    std::shared_ptr<SlotCallbackCounts> seen =
        std::make_shared<SlotCallbackCounts>();

   private:
    std::string mName;
    strategy::Requirements mNeeds;
};

TEST(MultiSlotBacktestTest,
     ValidatesSlotsDisjointSymbolsBasesFillOptionsAndAllocations) {
    auto data = Data(kCloses);
    data->SetSymbolInfo(
        {"ETH/USD", D("0.01"), D("0.00000001"), D("0.0001"), {}});
    data->SetSymbolInfo(
        {"BTC/USDT", D("0.01"), D("0.00000001"), D("0.0001"), {}});
    auto opts = Options();

    strategy::Requirements req_btc;
    req_btc.symbols = {"BTC/USD"};
    req_btc.bar_timeframes = {Timeframe::kH1};

    strategy::Requirements req_eth;
    req_eth.symbols = {"ETH/USD"};
    req_eth.bar_timeframes = {Timeframe::kH1};

    // Empty slots rejected.
    {
        auto res = RunBacktest(data, std::vector<backtest::BacktestSlot>{},
                               opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }
    // Null strategy rejected.
    {
        std::vector<backtest::BacktestSlot> slots;
        slots.push_back({"s0", "ma", nullptr, D("0"), {}});
        auto res = RunBacktest(data, std::move(slots), opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }
    // Negative allocation rejected.
    {
        std::vector<backtest::BacktestSlot> slots;
        slots.push_back(
            {"s0", "ma", std::make_unique<CustomSlotStrategy>("ma", req_btc),
             D("-10"), {}});
        auto res = RunBacktest(data, std::move(slots), opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }
    // Duplicate resolved labels rejected.
    {
        std::vector<backtest::BacktestSlot> slots;
        slots.push_back(
            {"", "ma", std::make_unique<CustomSlotStrategy>("ma", req_btc),
             D("0"), {}});
        slots.push_back(
            {"", "ma", std::make_unique<CustomSlotStrategy>("ma", req_eth),
             D("0"), {}});
        auto res = RunBacktest(data, std::move(slots), opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }
    // Shared normalized symbol rejected.
    {
        strategy::Requirements req_btc_lower = req_btc;
        req_btc_lower.symbols = {"btc-usd"};
        std::vector<backtest::BacktestSlot> slots;
        slots.push_back(
            {"s0", "ma", std::make_unique<CustomSlotStrategy>("ma", req_btc),
             D("0"), {}});
        slots.push_back(
            {"s1", "ma",
             std::make_unique<CustomSlotStrategy>("ma", req_btc_lower),
             D("0"), {}});
        auto res = RunBacktest(data, std::move(slots), opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }
    // Shared pair base asset (BTC/USD vs BTC/USDT) rejected.
    {
        strategy::Requirements req_btcusdt = req_btc;
        req_btcusdt.symbols = {"BTC/USDT"};
        std::vector<backtest::BacktestSlot> slots;
        slots.push_back(
            {"s0", "ma", std::make_unique<CustomSlotStrategy>("ma", req_btc),
             D("0"), {}});
        slots.push_back(
            {"s1", "ma",
             std::make_unique<CustomSlotStrategy>("ma", req_btcusdt),
             D("0"), {}});
        auto res = RunBacktest(data, std::move(slots), opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }
    // One slot's quote is another's base (ETH/BTC beside BTC/USD) rejected.
    {
        strategy::Requirements req_ethbtc = req_btc;
        req_ethbtc.symbols = {"ETH/BTC"};
        std::vector<backtest::BacktestSlot> slots;
        slots.push_back(
            {"s0", "ma", std::make_unique<CustomSlotStrategy>("ma", req_btc),
             D("0"), {}});
        slots.push_back(
            {"s1", "ma",
             std::make_unique<CustomSlotStrategy>("ma", req_ethbtc),
             D("0"), {}});
        auto res = RunBacktest(data, std::move(slots), opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
        EXPECT_NE(res.error().message.find("quotes in BTC"), std::string::npos)
            << res.error().message;
    }
    // CheckFillOptions validated per slot (quote slot + fill_timeframe fails).
    {
        strategy::Requirements req_q;
        req_q.symbols = {"ETH/USD"};
        req_q.quotes = true;
        std::vector<backtest::BacktestSlot> slots;
        slots.push_back(
            {"s0", "ma", std::make_unique<CustomSlotStrategy>("ma", req_btc),
             D("0"), {}});
        slots.push_back(
            {"s1", "mm", std::make_unique<CustomSlotStrategy>("mm", req_q),
             D("0"), {}});
        auto bad_opts = opts;
        bad_opts.fill_timeframe = Timeframe::kM15;
        auto res = RunBacktest(data, std::move(slots), bad_opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }
}

TEST(MultiSlotBacktestTest,
     SharedQuoteAttributionAllocationsRiskOverridesAndSymbolLabels) {
    auto data = std::make_shared<ReplayDataSource>();
    data->SetSymbolInfo({"BTC/USD", D("0.01"), D("0.001"), D("0.001"), {}});
    data->SetSymbolInfo({"ETH/USD", D("0.01"), D("0.001"), D("0.001"), {}});
    data->AddBars("BTC/USD", Timeframe::kH1,
                  Series({"100", "100", "120", "130"}));
    data->AddBars("ETH/USD", Timeframe::kH1,
                  Series({"50", "50", "40", "45"}));

    strategy::Requirements req0;
    req0.symbols = {"BTC/USD"};
    req0.bar_timeframes = {Timeframe::kH1};
    req0.warmup_bars = 1;

    strategy::Requirements req1 = req0;
    req1.symbols = {"ETH/USD"};

    auto s0 = std::make_unique<CustomSlotStrategy>("custom_btc", req0);
    s0->on_bar = [](strategy::Context& ctx, const types::Symbol&, Timeframe,
                    const types::Bar& bar) {
        if (bar.open_time == Hour(1)) {
            types::OrderRequest buy;
            buy.symbol = "BTC/USD";
            buy.side = Side::kBuy;
            buy.type = types::OrderType::kMarket;
            buy.quantity = D("10");  // notional 1000 @ 100
            EXPECT_TRUE(ctx.Venue().PlaceOrder(buy).has_value());
        } else if (bar.open_time == Hour(2)) {
            types::OrderRequest sell;
            sell.symbol = "BTC/USD";
            sell.side = Side::kSell;
            sell.type = types::OrderType::kMarket;
            sell.quantity = D("4");  // sell 4 @ 120 -> +80 realized
            EXPECT_TRUE(ctx.Venue().PlaceOrder(sell).has_value());
        }
    };

    int eth_risk_rejects = 0;
    auto s1 = std::make_unique<CustomSlotStrategy>("custom_eth", req1);
    s1->on_bar = [&](strategy::Context& ctx, const types::Symbol&, Timeframe,
                     const types::Bar& bar) {
        if (bar.open_time == Hour(1)) {
            // Exceeds [risk.eth_slot] max_order_notional = 300 -> rejected!
            types::OrderRequest big;
            big.symbol = "ETH/USD";
            big.side = Side::kBuy;
            big.type = types::OrderType::kMarket;
            big.quantity = D("10");  // 500 > 300
            auto rej = ctx.Venue().PlaceOrder(big);
            if (!rej && rej.error().category == ErrorCategory::kRejected) {
                ++eth_risk_rejects;
            }
            // Within [risk.eth_slot] max_order_notional = 300 -> allowed!
            types::OrderRequest ok_buy = big;
            ok_buy.quantity = D("5");  // 250 <= 300
            EXPECT_TRUE(ctx.Venue().PlaceOrder(ok_buy).has_value());
        }
    };

    trading::RiskLimits eth_risk;
    eth_risk.max_order_notional = D("300");

    std::vector<backtest::BacktestSlot> slots;
    slots.push_back(
        {"btc_slot", "ma_crossover", std::move(s0), D("4000"), {}});
    slots.push_back(
        {"eth_slot", "mean_reversion", std::move(s1), D("0"), eth_risk});

    BacktestOptions opts = Options();
    opts.start = Hour(1);
    opts.end = Hour(4);
    opts.fill_at_close = true;
    opts.paper.initial_balances = {{"USD", D("10000")}};

    auto result = RunBacktest(data, std::move(slots), opts);
    ASSERT_OK(result);
    EXPECT_EQ(eth_risk_rejects, 1);
    ASSERT_OK(result->summary);
    ASSERT_EQ(result->slots.size(), 2u);

    // Slot 0: bought 10 @ 100, sold 4 @ 120 (+80 realized), holds 6 @ 100
    // marked at 130 (+180 unrealized) -> net_pnl = +260, RoA = 260 / 4000.
    const auto& r0 = result->slots[0];
    EXPECT_EQ(r0.label, "btc_slot");
    EXPECT_EQ(r0.strategy, "ma_crossover");
    EXPECT_EQ(r0.quote_asset, "USD");
    EXPECT_EQ(r0.allocation, D("4000"));
    EXPECT_EQ(r0.realized, D("80"));
    EXPECT_EQ(r0.unrealized, D("180"));
    EXPECT_EQ(r0.net_pnl, D("260"));
    ASSERT_TRUE(r0.return_on_allocation.has_value());
    EXPECT_EQ(*r0.return_on_allocation, D("0.065"));
    EXPECT_EQ(r0.fills, 2u);
    EXPECT_EQ(r0.closing_fills, 1u);
    EXPECT_EQ(r0.winning_fills, 1u);

    // Slot 1: bought 5 @ 50, holds 5 @ 50 marked at 45 -> unrealized = -25.
    const auto& r1 = result->slots[1];
    EXPECT_EQ(r1.label, "eth_slot");
    EXPECT_EQ(r1.strategy, "mean_reversion");
    EXPECT_EQ(r1.quote_asset, "USD");
    EXPECT_EQ(r1.allocation, D("0"));
    EXPECT_EQ(r1.realized, D("0"));
    EXPECT_EQ(r1.unrealized, D("-25"));
    EXPECT_EQ(r1.net_pnl, D("-25"));
    EXPECT_FALSE(r1.return_on_allocation.has_value());

    // Combined portfolio net P&L equals sum of slot net_pnls (260 - 25 = 235).
    EXPECT_EQ(result->summary->start_equity, D("10000"));
    EXPECT_EQ(result->summary->end_equity, D("10235"));
    EXPECT_EQ(result->summary->end_equity - result->summary->start_equity,
              r0.net_pnl + r1.net_pnl);

    EXPECT_EQ(result->symbol_labels.at("BTC/USD"), "btc_slot");
    EXPECT_EQ(result->symbol_labels.at("ETH/USD"), "eth_slot");
}

// Strategy bars of different slots closing at the same time reach the slots
// in declaration order, even when a later slot's timeframe is finer.
TEST(MultiSlotBacktestTest, SimultaneousBarsReachSlotsInDeclarationOrder) {
    auto data = std::make_shared<ReplayDataSource>();
    data->SetSymbolInfo({"ETH/USD", D("0.01"), D("0.001"), D("0.001"), {}});
    data->SetSymbolInfo({"BTC/USD", D("0.01"), D("0.001"), D("0.001"), {}});
    data->AddBars("ETH/USD", Timeframe::kH4,
                  {BarAt(0, "20"), BarAt(4, "20")});
    data->AddBars("BTC/USD", Timeframe::kH1,
                  Series({"10", "10", "10", "10", "10", "10", "10", "10"}));

    strategy::Requirements coarse_needs;
    coarse_needs.symbols = {"ETH/USD"};
    coarse_needs.bar_timeframes = {Timeframe::kH4};
    coarse_needs.warmup_bars = 1;
    strategy::Requirements fine_needs;
    fine_needs.symbols = {"BTC/USD"};
    fine_needs.bar_timeframes = {Timeframe::kH1};
    fine_needs.warmup_bars = 1;

    std::vector<std::pair<std::string, types::Timestamp>> seen;
    auto coarse = std::make_unique<CustomSlotStrategy>("coarse", coarse_needs);
    coarse->on_bar = [&seen](strategy::Context& ctx, const types::Symbol&,
                             Timeframe, const types::Bar&) {
        seen.emplace_back("coarse", ctx.Now());
    };
    auto fine = std::make_unique<CustomSlotStrategy>("fine", fine_needs);
    fine->on_bar = [&seen](strategy::Context& ctx, const types::Symbol&,
                           Timeframe, const types::Bar&) {
        seen.emplace_back("fine", ctx.Now());
    };

    std::vector<backtest::BacktestSlot> slots;
    slots.push_back({"coarse", "ma", std::move(coarse), D("0"), {}});
    slots.push_back({"fine", "ma", std::move(fine), D("0"), {}});
    BacktestOptions opts = Options();  // Hour(4) to Hour(8)
    ASSERT_OK(RunBacktest(data, std::move(slots), opts));

    // At Hour(8) the 4h bar and the last 1h bar close together.
    std::vector<std::string> at_close;
    for (const auto& [who, when] : seen) {
        if (when == Hour(8)) {
            at_close.push_back(who);
        }
    }
    EXPECT_EQ(at_close, (std::vector<std::string>{"coarse", "fine"}));
}

TEST(MultiSlotBacktestTest,
     MultiQuoteSessionProducesSlotSummariesWhenCombinedSummaryFails) {
    auto data = std::make_shared<ReplayDataSource>();
    data->SetSymbolInfo({"SOL/USD", D("0.01"), D("0.001"), D("0.001"), {}});
    data->SetSymbolInfo({"ETH/BTC", D("0.0001"), D("0.001"), D("0.001"), {}});
    data->AddBars("SOL/USD", Timeframe::kH1,
                  Series({"50000", "50000", "60000"}));
    data->AddBars("ETH/BTC", Timeframe::kH1,
                  Series({"0.05", "0.05", "0.06"}));

    strategy::Requirements req_btc;
    req_btc.symbols = {"SOL/USD"};
    req_btc.bar_timeframes = {Timeframe::kH1};
    req_btc.warmup_bars = 1;

    strategy::Requirements req_eth = req_btc;
    req_eth.symbols = {"ETH/BTC"};

    auto s0 = std::make_unique<CustomSlotStrategy>("btc_s", req_btc);
    s0->on_bar = [](strategy::Context& ctx, const types::Symbol&, Timeframe,
                    const types::Bar& bar) {
        if (bar.open_time == Hour(1)) {
            types::OrderRequest buy;
            buy.symbol = "SOL/USD";
            buy.side = Side::kBuy;
            buy.type = types::OrderType::kMarket;
            buy.quantity = D("0.1");  // costs 5000 USD
            EXPECT_TRUE(ctx.Venue().PlaceOrder(buy).has_value());
        }
    };
    auto s1 = std::make_unique<CustomSlotStrategy>("eth_s", req_eth);
    s1->on_bar = [](strategy::Context& ctx, const types::Symbol&, Timeframe,
                    const types::Bar& bar) {
        if (bar.open_time == Hour(1)) {
            types::OrderRequest buy;
            buy.symbol = "ETH/BTC";
            buy.side = Side::kBuy;
            buy.type = types::OrderType::kMarket;
            buy.quantity = D("20");  // spends 1.0 BTC from 5 BTC bankroll!
            EXPECT_TRUE(ctx.Venue().PlaceOrder(buy).has_value());
        }
    };

    std::vector<backtest::BacktestSlot> slots;
    slots.push_back({"sol_usd", "ma", std::move(s0), D("10000"), {}});
    slots.push_back({"eth_btc", "ma", std::move(s1), D("5"), {}});

    BacktestOptions opts = Options();
    opts.start = Hour(1);
    opts.end = Hour(3);
    opts.fill_at_close = true;
    opts.paper.initial_balances = {{"USD", D("10000")}, {"BTC", D("5")}};

    auto result = RunBacktest(data, std::move(slots), opts);
    ASSERT_OK(result);
    ASSERT_FALSE(result->summary.has_value());
    EXPECT_EQ(result->summary.error().category,
              ErrorCategory::kInvalidArgument);

    ASSERT_EQ(result->slots.size(), 2u);
    const auto& s_btc = result->slots[0];
    EXPECT_EQ(s_btc.quote_asset, "USD");
    ASSERT_EQ(s_btc.symbols.size(), 1u);
    EXPECT_EQ(s_btc.symbols[0].start_held, D("0"));
    EXPECT_EQ(s_btc.symbols[0].min_held, D("0"));
    EXPECT_EQ(s_btc.symbols[0].max_held, D("0.1"));
    EXPECT_EQ(s_btc.symbols[0].end_held, D("0.1"));
    EXPECT_EQ(s_btc.unrealized, D("1000"));  // 0.1 * (60000 - 50000) USD
    EXPECT_EQ(s_btc.net_pnl, D("1000"));

    const auto& s_eth = result->slots[1];
    EXPECT_EQ(s_eth.quote_asset, "BTC");
    EXPECT_EQ(s_eth.symbols[0].end_held, D("20"));
    EXPECT_EQ(s_eth.unrealized, D("0.2"));  // 20 * (0.06 - 0.05) BTC
    EXPECT_EQ(s_eth.net_pnl, D("0.2"));
}

TEST(MultiSlotBacktestTest,
     MixedQuoteSlotAndBarSlotReplayAndPerSlotLoadReplayData) {
    // 1. Per-slot LoadReplayData loads each symbol's own timeframes, warmup,
    // fill_timeframe, and quote requirement independently.
    {
        class CountingSource final : public ReplayDataSource {
           public:
            mutable std::vector<
                std::tuple<types::Symbol, Timeframe, types::Timestamp>>
                bar_queries;
            types::Result<std::vector<types::Bar>> GetBars(
                const types::Symbol& symbol, Timeframe timeframe,
                types::Timestamp start, types::Timestamp end) override {
                bar_queries.emplace_back(symbol, timeframe, start);
                return ReplayDataSource::GetBars(symbol, timeframe, start, end);
            }
        };

        CountingSource src;
        src.SetSymbolInfo(
            {"BTC/USD", D("0.01"), D("0.001"), D("0.001"), {}});
        src.SetSymbolInfo(
            {"ETH/USD", D("0.01"), D("0.001"), D("0.001"), {}});
        src.AddBars("BTC/USD", Timeframe::kH1,
                    Series({"10", "10", "10", "10", "10", "10"}));
        src.AddBars("ETH/USD", Timeframe::kH4,
                    {BarAt(0, "20"), BarAt(4, "20")});

        strategy::Requirements n0;
        n0.symbols = {"BTC/USD"};
        n0.bar_timeframes = {Timeframe::kH1};
        n0.warmup_bars = 3;

        strategy::Requirements n1;
        n1.symbols = {"ETH/USD"};
        n1.bar_timeframes = {Timeframe::kH4};
        n1.warmup_bars = 1;

        const strategy::Requirements all_needs[] = {n0, n1};
        auto loaded = backtest::LoadReplayData(
            src, all_needs, Hour(4), Hour(6), {}, Timeframe::kM15);
        ASSERT_OK(loaded);

        // BTC/USD queried for 1h (warmup 3 -> start Hour(0)) and 15m (warmup 0
        // -> start Hour(4) - 15m), never 4h; ETH/USD queried for 4h and 15m,
        // never 1h!
        ASSERT_EQ(src.bar_queries.size(), 4u);
        EXPECT_EQ(std::get<0>(src.bar_queries[0]), "BTC/USD");
        EXPECT_EQ(std::get<1>(src.bar_queries[0]), Timeframe::kH1);
        EXPECT_EQ(std::get<2>(src.bar_queries[0]), Hour(0));
        EXPECT_EQ(std::get<0>(src.bar_queries[1]), "BTC/USD");
        EXPECT_EQ(std::get<1>(src.bar_queries[1]), Timeframe::kM15);
        EXPECT_EQ(std::get<0>(src.bar_queries[2]), "ETH/USD");
        EXPECT_EQ(std::get<1>(src.bar_queries[2]), Timeframe::kH4);
        EXPECT_EQ(std::get<0>(src.bar_queries[3]), "ETH/USD");
        EXPECT_EQ(std::get<1>(src.bar_queries[3]), Timeframe::kM15);
    }

    // 2. Mixed quote slot (ZEC/USD) + bar-only slot (BTC/USD) in one backtest.
    auto data = std::make_shared<ReplayDataSource>();
    data->SetSymbolInfo({"ZEC/USD", D("0.01"), D("0.001"), D("0.001"), {}});
    data->SetSymbolInfo({"BTC/USD", D("0.01"), D("0.001"), D("0.001"), {}});

    types::Quote q1;
    q1.symbol = "ZEC/USD";
    q1.venue = "replay";
    q1.seq = 1;
    q1.received_time = Hour(1) + std::chrono::minutes(10);
    q1.bid = D("99");
    q1.ask = D("100");
    types::Quote q2 = q1;
    q2.seq = 2;
    q2.received_time = Hour(1) + std::chrono::minutes(40);
    q2.bid = D("119");
    q2.ask = D("121");  // mid = 120
    // Mid-bar quote at Hour(2)+10m arrives AFTER BTC/USD's deferred market buy
    // filled at Hour(2)'s open (550, above Hour(1)'s close 500) and BEFORE
    // Hour(2)'s BTC/USD bar closes at Hour(3): observe() must flush fed[btc]
    // (550) so BTC is not valued at the stale 500 close (0 phantom drawdown!).
    types::Quote q3 = q2;
    q3.seq = 3;
    q3.received_time = Hour(2) + std::chrono::minutes(10);
    data->AddQuotes("ZEC/USD", {q1, q2, q3});

    // Even if BTC/USD has stray quotes in ReplayDataSource, its bar-only slot
    // must ignore them and walk BTC/USD's 1h bars! Also include a duplicate
    // raw/normalized alias ("btc-usd") in req_btc.symbols to verify dedup.
    data->SetSymbolInfo({"btc-usd", D("0.01"), D("0.001"), D("0.001"), {}});
    types::Quote stray_btc = q1;
    stray_btc.symbol = "BTC/USD";
    stray_btc.bid = D("999999");
    stray_btc.ask = D("999999");
    data->AddQuotes("BTC/USD", {stray_btc});
    data->AddBars("BTC/USD", Timeframe::kH1,
                  Series({"500", "500", "550"}));

    strategy::Requirements req_zec;
    req_zec.symbols = {"ZEC/USD"};
    req_zec.quotes = true;

    strategy::Requirements req_btc;
    req_btc.symbols = {"BTC/USD", "btc-usd"};
    req_btc.bar_timeframes = {Timeframe::kH1};
    req_btc.warmup_bars = 1;

    auto s_zec = std::make_unique<CustomSlotStrategy>("mm", req_zec);
    auto zec_seen = s_zec->seen;
    s_zec->on_quote = [](strategy::Context& ctx, const types::Quote& q) {
        if (q.seq == 1) {
            types::OrderRequest buy;
            buy.symbol = "ZEC/USD";
            buy.side = Side::kBuy;
            buy.type = types::OrderType::kMarket;
            buy.quantity = D("2");  // fills at ask = 100
            EXPECT_TRUE(ctx.Venue().PlaceOrder(buy).has_value());
        }
    };

    auto s_btc = std::make_unique<CustomSlotStrategy>("bar_s", req_btc);
    auto btc_seen = s_btc->seen;
    s_btc->on_bar = [](strategy::Context& ctx, const types::Symbol&, Timeframe,
                       const types::Bar& bar) {
        if (bar.open_time == Hour(1)) {
            types::OrderRequest buy;
            buy.symbol = "BTC/USD";
            buy.side = Side::kBuy;
            buy.type = types::OrderType::kMarket;
            buy.quantity = D("1");  // fills at Hour(2) open = 550
            EXPECT_TRUE(ctx.Venue().PlaceOrder(buy).has_value());
        }
    };

    std::vector<backtest::BacktestSlot> slots;
    slots.push_back({"zec_q", "market_maker", std::move(s_zec), D("1000"), {}});
    slots.push_back({"btc_b", "ma_crossover", std::move(s_btc), D("2000"), {}});

    BacktestOptions opts = Options();
    opts.start = Hour(1);
    opts.end = Hour(3);
    opts.paper.initial_balances = {{"USD", D("10000")}};

    auto result = RunBacktest(data, std::move(slots), opts);
    ASSERT_OK(result);
    EXPECT_EQ(result->quotes_replayed, 3u);
    EXPECT_EQ(result->bars_replayed, 2u);
    EXPECT_EQ(zec_seen->quotes_seen, 3);
    EXPECT_EQ(btc_seen->quotes_seen, 0);
    EXPECT_EQ(btc_seen->bars_seen, 2);
    ASSERT_OK(result->summary);
    ASSERT_EQ(result->summary->symbols.size(), 2u);
    // BTC bought 1 @ 550 at Hour(2) open is valued immediately at 550 on q3
    // (Hour(2)+10m) rather than the stale 500 close -> zero phantom drawdown!
    EXPECT_EQ(result->summary->max_drawdown, D("0"));
    ASSERT_EQ(result->slots.size(), 2u);
    EXPECT_EQ(result->slots[0].net_pnl, D("40"));
    EXPECT_EQ(result->slots[1].net_pnl, D("0"));
}

TEST(MultiSlotBacktestTest,
     OnStartFailFastAndRuntimeHookExceptionsFailWithInternalError) {
    auto data = std::make_shared<ReplayDataSource>();
    data->SetSymbolInfo({"BTC/USD", D("0.01"), D("0.001"), D("0.001"), {}});
    data->SetSymbolInfo({"ETH/USD", D("0.01"), D("0.001"), D("0.001"), {}});
    data->AddBars("BTC/USD", Timeframe::kH1, Series({"100", "100", "110"}));
    data->AddBars("ETH/USD", Timeframe::kH1, Series({"50", "50", "60"}));

    strategy::Requirements req0;
    req0.symbols = {"BTC/USD"};
    req0.bar_timeframes = {Timeframe::kH1};
    req0.warmup_bars = 1;
    strategy::Requirements req1 = req0;
    req1.symbols = {"ETH/USD"};

    BacktestOptions opts = Options();
    opts.start = Hour(1);
    opts.end = Hour(3);
    opts.paper.initial_balances = {{"USD", D("10000")}};

    // 1. OnStart exception fails RunBacktest with kInternal.
    {
        auto s0 = std::make_unique<CustomSlotStrategy>("s0", req0);
        auto s1 = std::make_unique<CustomSlotStrategy>("s1", req1);
        s1->on_start = [](strategy::Context&) {
            throw std::runtime_error("on_start boom");
        };
        std::vector<backtest::BacktestSlot> slots;
        slots.push_back({"btc", "s0", std::move(s0), D("0"), {}});
        slots.push_back({"eth", "s1", std::move(s1), D("0"), {}});
        auto res = RunBacktest(data, std::move(slots), opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInternal);
    }

    // 2. Multi-slot runtime OnBar exception fails RunBacktest immediately with
    // kInternal rather than disabling the slot and returning partial numbers.
    {
        auto s0 = std::make_unique<CustomSlotStrategy>("s0", req0);
        auto s1 = std::make_unique<CustomSlotStrategy>("s1", req1);
        auto s1_seen = s1->seen;
        s0->on_bar = [](strategy::Context&, const types::Symbol&, Timeframe,
                        const types::Bar&) {
            throw std::runtime_error("runtime on_bar boom");
        };
        std::vector<backtest::BacktestSlot> slots;
        slots.push_back({"btc", "s0", std::move(s0), D("0"), {}});
        slots.push_back({"eth", "s1", std::move(s1), D("0"), {}});
        auto res = RunBacktest(data, std::move(slots), opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInternal);
        EXPECT_EQ(s1_seen->bars_seen, 0);
    }

    // 3. Single-strategy RunBacktest runtime OnFill exception also fails
    // immediately with kInternal.
    {
        auto s0 = std::make_unique<CustomSlotStrategy>("s0", req0);
        s0->on_bar = [](strategy::Context& ctx, const types::Symbol&, Timeframe,
                        const types::Bar& bar) {
            if (bar.open_time == Hour(1)) {
                types::OrderRequest buy;
                buy.symbol = "BTC/USD";
                buy.side = Side::kBuy;
                buy.type = types::OrderType::kMarket;
                buy.quantity = D("1");
                EXPECT_TRUE(ctx.Venue().PlaceOrder(buy).has_value());
            }
        };
        s0->on_fill = [](strategy::Context&, const types::Fill&) {
            throw std::runtime_error("on_fill boom");
        };
        auto res = RunBacktest(data, std::move(s0), opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInternal);
    }

    // 4. Multi-slot OnTimer exception inside run_sessions fails immediately
    // with kInternal.
    {
        strategy::Requirements req_timer = req0;
        req_timer.timer_interval = std::chrono::minutes(10);
        auto s0 = std::make_unique<CustomSlotStrategy>("s0", req_timer);
        auto s1 = std::make_unique<CustomSlotStrategy>("s1", req1);
        s0->on_timer = [](strategy::Context&) {
            throw std::runtime_error("on_timer boom");
        };
        std::vector<backtest::BacktestSlot> slots;
        slots.push_back({"btc", "s0", std::move(s0), D("0"), {}});
        slots.push_back({"eth", "s1", std::move(s1), D("0"), {}});
        auto res = RunBacktest(data, std::move(slots), opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInternal);
    }

    // 5. OnStop exception in Runner::End() fails RunBacktest with kInternal.
    {
        auto s0 = std::make_unique<CustomSlotStrategy>("s0", req0);
        auto s1 = std::make_unique<CustomSlotStrategy>("s1", req1);
        s1->on_stop = [](strategy::Context&) {
            throw std::runtime_error("on_stop boom");
        };
        std::vector<backtest::BacktestSlot> slots;
        slots.push_back({"btc", "s0", std::move(s0), D("0"), {}});
        slots.push_back({"eth", "s1", std::move(s1), D("0"), {}});
        auto res = RunBacktest(data, std::move(slots), opts);
        ASSERT_FALSE(res);
        EXPECT_EQ(res.error().category, ErrorCategory::kInternal);

        auto single = std::make_unique<CustomSlotStrategy>("s0", req0);
        single->on_stop = [](strategy::Context&) {
            throw std::runtime_error("single on_stop boom");
        };
        auto sres = RunBacktest(data, std::move(single), opts);
        ASSERT_FALSE(sres);
        EXPECT_EQ(sres.error().category, ErrorCategory::kInternal);
    }
}

namespace {

config::LoadOptions NoBtEnv(std::map<std::string, std::string> env = {}) {
    config::LoadOptions o;
    o.getenv = [env](const std::string& k) -> std::optional<std::string> {
        if (const auto it = env.find(k); it != env.end()) {
            return it->second;
        }
        return std::nullopt;
    };
    return o;
}

types::Bar MakeOhlcBar(types::Timestamp open_time, const std::string& o,
                       const std::string& h, const std::string& l,
                       const std::string& c) {
    types::Bar b;
    b.open_time = open_time;
    b.open = D(o.c_str());
    b.high = D(h.c_str());
    b.low = D(l.c_str());
    b.close = D(c.c_str());
    b.volume = D("250");
    return b;
}

std::string QueryParam(std::string_view query, std::string_view key) {
    std::size_t pos = 0;
    while (pos < query.size()) {
        const auto amp = query.find('&', pos);
        const std::size_t len =
            amp == std::string_view::npos ? query.size() - pos : amp - pos;
        const auto part = query.substr(pos, len);
        if (const auto eq = part.find('='); eq != std::string_view::npos &&
                                            part.substr(0, eq) == key) {
            return std::string(part.substr(eq + 1));
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return {};
}

class MockBinanceLoopbackServer {
   public:
    struct KlineRow {
        std::int64_t open_ms = 0;
        std::string json_row;
    };

    MockBinanceLoopbackServer()
        : mListen(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        if (mListen < 0) {
            return;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        socklen_t len = sizeof addr;
        if (::bind(mListen, reinterpret_cast<sockaddr*>(&addr), sizeof addr) !=
                0 ||
            ::listen(mListen, 16) != 0 ||
            ::getsockname(mListen, reinterpret_cast<sockaddr*>(&addr), &len) !=
                0) {
            ::close(mListen);
            mListen = -1;
            return;
        }
        mPort = ntohs(addr.sin_port);
        BuildDataset();
        mThread = std::thread([this] { Loop(); });
    }

    ~MockBinanceLoopbackServer() {
        mStopping.store(true);
        if (mListen >= 0) {
            ::shutdown(mListen, SHUT_RDWR);
        }
        if (mThread.joinable()) {
            mThread.join();
        }
        if (mListen >= 0) {
            ::close(mListen);
        }
    }

    bool Listening() const { return mListen >= 0 && mPort != 0; }

    std::string BaseUrl() const {
        return "http://127.0.0.1:" + std::to_string(mPort);
    }

    std::string WsBaseUrl() const {
        return "ws://127.0.0.1:" + std::to_string(mPort);
    }

   private:
    static std::string FormatFixed(double x, int decimals) {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(decimals) << x;
        return oss.str();
    }

    void BuildDataset() {
        static constexpr std::int64_t kT0Ms = 1'767'225'600LL * 1000LL;
        static constexpr std::int64_t kHourMs = 3'600LL * 1000LL;
        static constexpr int kPattern[96] = {
            100, 101, 100, 101, 100, 101, 100, 101, 100, 101, 100, 101,
            100, 101, 100, 101, 100, 101, 100, 101, 100, 101, 100, 101,
            100, 101, 100, 101, 100, 101, 100, 101, 100, 101, 100, 101,
            100, 101, 100, 101, 100, 101, 100, 101, 100, 101, 100, 101,
            100, 94,  86,  78,  80,  96,  110, 114, 112, 110, 111, 110,
            109, 103, 95,  84,  85,  100, 115, 118, 116, 115, 114, 115,
            115, 114, 115, 114, 115, 114, 115, 114, 115, 114, 115, 114,
            115, 114, 115, 114, 115, 114, 115, 114, 115, 114, 115, 115,
        };

        const auto make_mr = [&](double scale) {
            std::vector<KlineRow> rows;
            rows.reserve(96);
            const int dec = scale < 1.0 ? 4 : 2;
            for (int i = 0; i < 96; ++i) {
                const std::int64_t open_ms = kT0Ms + i * kHourMs;
                const std::int64_t close_ms = open_ms + kHourMs - 1;
                const double p = kPattern[i] * scale;
                std::ostringstream row;
                row << '[' << open_ms << ",\"" << FormatFixed(p, dec) << "\",\""
                    << FormatFixed(p * 1.01, dec) << "\",\""
                    << FormatFixed(p * 0.99, dec) << "\",\""
                    << FormatFixed(p, dec) << "\",\"250.0\"," << close_ms
                    << ",\"0\",100,\"0\",\"0\",\"0\"]";
                rows.push_back(KlineRow{open_ms, row.str()});
            }
            return rows;
        };

        const auto make_trend = [&](double base) {
            std::vector<KlineRow> rows;
            rows.reserve(96);
            for (int i = 0; i < 96; ++i) {
                const std::int64_t open_ms = kT0Ms + i * kHourMs;
                const std::int64_t close_ms = open_ms + kHourMs - 1;
                const double p = base + i * (base * 0.015);
                std::ostringstream row;
                row << '[' << open_ms << ",\"" << FormatFixed(p, 2) << "\",\""
                    << FormatFixed(p * 1.01, 2) << "\",\""
                    << FormatFixed(p * 0.99, 2) << "\",\"" << FormatFixed(p, 2)
                    << "\",\"500.0\"," << close_ms
                    << ",\"0\",100,\"0\",\"0\",\"0\"]";
                rows.push_back(KlineRow{open_ms, row.str()});
            }
            return rows;
        };

        mKlines["BTCUSD"] = make_mr(100.0);
        mKlines["ETHUSD"] = make_mr(20.0);
        mKlines["SOLUSD"] = make_trend(40.0);
        mKlines["ADAUSD"] = make_trend(10.0);
        mKlines["ETHBTC"] = make_mr(0.05);
        mKlines["XRPUSD"] = make_mr(100.0);

        mFilters["BTCUSD"] = {"0.01", "0.001", "0.001", "1"};
        mFilters["ETHUSD"] = {"0.01", "0.001", "0.001", "1"};
        mFilters["SOLUSD"] = {"0.01", "0.01", "0.01", "1"};
        mFilters["ADAUSD"] = {"0.01", "0.01", "0.01", "1"};
        mFilters["ETHBTC"] = {"0.0001", "0.01", "0.01", "0.001"};
        mFilters["XRPUSD"] = {"0.01", "0.001", "0.001", "1"};
    }

    std::pair<int, std::string> Route(std::string_view target) const {
        const auto qpos = target.find('?');
        const auto path = qpos == std::string_view::npos
                              ? target
                              : target.substr(0, qpos);
        const auto qs = qpos == std::string_view::npos
                            ? std::string_view{}
                            : target.substr(qpos + 1);
        if (path == "/api/v3/exchangeInfo") {
            const std::string sym = QueryParam(qs, "symbol");
            const auto it = mFilters.find(sym);
            if (it == mFilters.end()) {
                return {404, R"({"code":-1121,"msg":"Invalid symbol."})"};
            }
            const auto& [tick, step, min_qty, min_notional] = it->second;
            std::ostringstream body;
            body << R"({"symbols":[{"symbol":")" << sym
                 << R"(","status":"TRADING","filters":[)"
                 << R"({"filterType":"PRICE_FILTER","tickSize":")" << tick
                 << R"("},{"filterType":"LOT_SIZE","stepSize":")" << step
                 << R"(","minQty":")" << min_qty
                 << R"("},{"filterType":"NOTIONAL","minNotional":")"
                 << min_notional << R"("}]}]})";
            return {200, body.str()};
        }
        if (path == "/api/v3/klines") {
            const std::string sym = QueryParam(qs, "symbol");
            const std::string s_str = QueryParam(qs, "startTime");
            const std::string e_str = QueryParam(qs, "endTime");
            const std::string l_str = QueryParam(qs, "limit");
            const std::int64_t start_ms =
                s_str.empty() ? 0 : std::strtoll(s_str.c_str(), nullptr, 10);
            const std::int64_t end_ms =
                e_str.empty() ? 1'000'000'000'000'000'000LL
                              : std::strtoll(e_str.c_str(), nullptr, 10);
            const std::size_t limit =
                l_str.empty()
                    ? 1000u
                    : static_cast<std::size_t>(
                          std::strtoull(l_str.c_str(), nullptr, 10));
            std::ostringstream out;
            out << '[';
            if (const auto it = mKlines.find(sym); it != mKlines.end()) {
                std::size_t emitted = 0;
                for (const auto& row : it->second) {
                    if (row.open_ms >= start_ms && row.open_ms <= end_ms) {
                        if (emitted > 0) {
                            out << ',';
                        }
                        out << row.json_row;
                        if (++emitted >= limit) {
                            break;
                        }
                    }
                }
            }
            out << ']';
            return {200, out.str()};
        }
        return {404, R"({"msg":"not found"})"};
    }

    void Loop() {
        while (!mStopping.load()) {
            const int fd =
                ::accept4(mListen, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd < 0) {
                if (mStopping.load()) {
                    return;
                }
                continue;
            }
            timeval io_tv{};
            io_tv.tv_sec = 2;
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &io_tv,
                               sizeof io_tv);
            (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &io_tv,
                               sizeof io_tv);
            std::string req;
            char buf[4096];
            while (req.find("\r\n\r\n") == std::string::npos) {
                const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                if (n <= 0) {
                    break;
                }
                req.append(buf, static_cast<std::size_t>(n));
            }
            std::string_view target = "/";
            if (const auto sp1 = req.find(' '); sp1 != std::string::npos) {
                if (const auto sp2 = req.find(' ', sp1 + 1);
                    sp2 != std::string::npos) {
                    target =
                        std::string_view(req).substr(sp1 + 1, sp2 - sp1 - 1);
                }
            }
            const auto [status, body] = Route(target);
            const std::string reply =
                "HTTP/1.1 " + std::to_string(status) +
                (status == 200 ? " OK\r\n" : " Not Found\r\n") +
                "Content-Type: application/json\r\nContent-Length: " +
                std::to_string(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body;
            std::size_t sent = 0;
            while (sent < reply.size()) {
                const ssize_t n = ::send(fd, reply.data() + sent,
                                         reply.size() - sent, MSG_NOSIGNAL);
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                if (n <= 0) {
                    break;
                }
                sent += static_cast<std::size_t>(n);
            }
            ::shutdown(fd, SHUT_WR);
            ::close(fd);
        }
    }

    int mListen = -1;
    std::uint16_t mPort = 0;
    std::atomic<bool> mStopping{false};
    std::map<std::string, std::vector<KlineRow>> mKlines;
    std::map<std::string, std::array<std::string, 4>> mFilters;
    std::thread mThread;
};

struct AppRunResult {
    int exit_code = -1;
    std::string output;
    bool timed_out = false;
};

AppRunResult RunCliSubprocess(
    const std::filesystem::path& app, std::span<const std::string> args,
    const std::map<std::string, std::string>& extra_env = {},
    std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
    int pipefd[2]{-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC) != 0) {
        return {-1, "pipe failed", false};
    }
    const int cur_flags = ::fcntl(pipefd[0], F_GETFL, 0);
    if (cur_flags >= 0) {
        (void)::fcntl(pipefd[0], F_SETFL, cur_flags | O_NONBLOCK);
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipefd[1]);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);

    std::vector<std::string> argv_storage;
    argv_storage.reserve(1 + args.size());
    argv_storage.push_back(app.string());
    for (const auto& a : args) {
        argv_storage.push_back(a);
    }
    std::vector<char*> argv;
    argv.reserve(argv_storage.size() + 1);
    for (auto& s : argv_storage) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    std::vector<std::string> env_storage;
    for (char** e = ::environ; e && *e; ++e) {
        const std::string_view entry(*e);
        if (entry.starts_with("KESTREL_")) {
            continue;
        }
        env_storage.emplace_back(entry);
    }
    for (const auto& [k, v] : extra_env) {
        env_storage.push_back(k + "=" + v);
    }
    std::vector<char*> envp;
    envp.reserve(env_storage.size() + 1);
    for (auto& s : env_storage) {
        envp.push_back(s.data());
    }
    envp.push_back(nullptr);

    pid_t pid = 0;
    const int rc = ::posix_spawn(&pid, app.c_str(), &actions, &attr,
                                 argv.data(), envp.data());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    ::close(pipefd[1]);
    if (rc != 0) {
        ::close(pipefd[0]);
        return {-1, "posix_spawn failed", false};
    }

    std::string out;
    bool pipe_open = true;
    const auto drain_pipe = [&] {
        char buf[4096];
        while (pipe_open) {
            const ssize_t n = ::read(pipefd[0], buf, sizeof buf);
            if (n > 0) {
                out.append(buf, static_cast<std::size_t>(n));
            } else if (n == 0) {
                pipe_open = false;
            } else if (errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
    };

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int status = 0;
    bool reaped = false;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pipe_open) {
            const auto rem =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now());
            const int wait_ms =
                static_cast<int>(std::clamp<std::int64_t>(rem.count(), 1, 25));
            pollfd pfd{pipefd[0], POLLIN, 0};
            (void)::poll(&pfd, 1, wait_ms);
            drain_pipe();
        }
        pid_t w = 0;
        do {
            w = ::waitpid(pid, &status, WNOHANG);
        } while (w < 0 && errno == EINTR);
        if (w == pid) {
            reaped = true;
            break;
        }
        if (!pipe_open) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    bool timed_out = false;
    if (!reaped) {
        timed_out = true;
        if (::kill(-pid, SIGKILL) != 0) {
            (void)::kill(pid, SIGKILL);
        }
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    drain_pipe();
    ::close(pipefd[0]);
    return {(!timed_out && WIFEXITED(status)) ? WEXITSTATUS(status) : -1,
            std::move(out), timed_out};
}

}  // namespace

TEST(MultiSlotBacktestTest,
     ConfiguredSessionRunsRealMeanReversionAndAllocatedTrendEnsemble) {
    const auto build_mr_bars = [](int base_px) {
        static constexpr int kPrices[24] = {
            100, 101, 100, 101, 100, 101, 95,  88,  80,  82,  95,  108,
            112, 110, 109, 110, 104, 96,  86,  88,  102, 114, 115, 115};
        std::vector<types::Bar> bars;
        bars.reserve(24);
        for (int i = 0; i < 24; ++i) {
            const int p = (kPrices[i] * base_px) / 100;
            const std::string ps = std::to_string(p);
            bars.push_back(MakeOhlcBar(Hour(i + 1), ps, std::to_string(p + 2),
                                       std::to_string(std::max(1, p - 2)), ps));
        }
        return bars;
    };

    const auto build_trend_bars = [](int start_px) {
        std::vector<types::Bar> bars;
        bars.reserve(24);
        for (int i = 0; i < 24; ++i) {
            const int p = start_px + i * 3;
            const std::string ps = std::to_string(p);
            bars.push_back(MakeOhlcBar(Hour(i + 1), ps, std::to_string(p + 2),
                                       std::to_string(std::max(1, p - 1)), ps));
        }
        return bars;
    };

    const auto run_configured_backtest =
        [](const config::Configuration& cfg,
           const std::shared_ptr<ReplayDataSource>& replay,
           const BacktestOptions& opts) {
            auto session =
                BuildConfiguredSession(cfg, /*use_paper_quote_asset=*/true);
            EXPECT_TRUE(session.has_value());
            std::vector<backtest::BacktestSlot> slots;
            if (session) {
                for (auto& s : session->slots) {
                    slots.push_back(backtest::BacktestSlot{
                        std::move(s.label), std::move(s.strategy_name),
                        std::move(s.strategy), s.allocation,
                        std::move(s.risk_overrides)});
                }
            }
            BacktestOptions full = opts;
            if (session) {
                full.risk = session->risk;
            }
            return RunBacktest(replay, std::move(slots), full);
        };

    // 1. Shared USD quote across 3 real strategies (`mean_reversion` x2 +
    // allocated `trend_ensemble`).
    auto usd_cfg = config::BinanceUSConfiguration::Parse(
        R"(
[general]
provider = "binanceus"
mode = "paper"

[paper]
initial_balances = { USD = "15000" }
maker_fee_bps = 10
taker_fee_bps = 10
slippage_bps = 0

[[strategies]]
label = "btc_mr"
strategy = "mean_reversion"
symbol = "BTC/USD"
timeframe = "1h"
rsi_period = 3
oversold = 35
overbought = 65
quantity = "5"

[[strategies]]
label = "eth_mr"
strategy = "mean_reversion"
symbol = "ETH/USD"
timeframe = "1h"
rsi_period = 3
oversold = 35
overbought = 65
quantity = "8"

[[strategies]]
strategy = "trend_ensemble"
symbols = ["SOL/USD", "ADA/USD"]
timeframe = "1h"
lookbacks = [3]
vol_bars = 3
target_vol = "5.0"
allocation = "4000"
invest_fraction = "0.90"
)",
        NoBtEnv());
    ASSERT_OK(usd_cfg);

    auto replay = std::make_shared<ReplayDataSource>();
    for (const char* s : {"BTC/USD", "ETH/USD", "SOL/USD", "ADA/USD"}) {
        replay->SetSymbolInfo({s, D("0.01"), D("0.001"), D("0.001"), D("1")});
    }
    replay->AddBars("BTC/USD", Timeframe::kH1, build_mr_bars(100));
    replay->AddBars("ETH/USD", Timeframe::kH1, build_mr_bars(200));
    replay->AddBars("SOL/USD", Timeframe::kH1, build_trend_bars(50));
    replay->AddBars("ADA/USD", Timeframe::kH1, build_trend_bars(30));

    BacktestOptions opts;
    opts.paper = usd_cfg->GetPaperOptions();
    opts.start = Hour(10);
    opts.end = Hour(25);
    auto usd_res = run_configured_backtest(*usd_cfg, replay, opts);
    ASSERT_OK(usd_res);
    ASSERT_OK(usd_res->summary);
    ASSERT_EQ(usd_res->slots.size(), 3u);
    std::size_t sum_fills = 0;
    for (std::size_t i = 0; i < usd_res->slots.size(); ++i) {
        const auto& sl = usd_res->slots[i];
        EXPECT_EQ(sl.quote_asset, "USD");
        EXPECT_GT(sl.fills, 0u) << sl.label;
        EXPECT_EQ(sl.net_pnl, sl.realized + sl.unrealized);
        sum_fills += sl.fills;
    }
    EXPECT_EQ(sum_fills, usd_res->fills.size());
    EXPECT_EQ(usd_res->summary->fills, usd_res->fills.size());
    EXPECT_FALSE(usd_res->slots[0].return_on_allocation.has_value());
    EXPECT_FALSE(usd_res->slots[1].return_on_allocation.has_value());
    EXPECT_TRUE(usd_res->slots[2].return_on_allocation.has_value());

    // 2. Mixed-quote configured session (XRP/USD in USD + ETH/BTC in BTC).
    auto mixed_cfg = config::BinanceUSConfiguration::Parse(
        R"(
[general]
provider = "binanceus"
mode = "paper"

[paper]
initial_balances = { USD = "10000", BTC = "50" }

[[strategies]]
label = "usd_slot"
strategy = "mean_reversion"
symbol = "XRP/USD"
timeframe = "1h"
rsi_period = 3
oversold = 35
overbought = 65
quantity = "2"

[[strategies]]
label = "btc_slot"
strategy = "mean_reversion"
symbol = "ETH/BTC"
timeframe = "1h"
rsi_period = 3
oversold = 35
overbought = 65
quantity = "1"
)",
        NoBtEnv());
    ASSERT_OK(mixed_cfg);

    auto mixed_replay = std::make_shared<ReplayDataSource>();
    mixed_replay->SetSymbolInfo(
        {"XRP/USD", D("0.01"), D("0.001"), D("0.001"), D("1")});
    mixed_replay->SetSymbolInfo(
        {"ETH/BTC", D("0.0001"), D("0.001"), D("0.001"), D("0.001")});
    mixed_replay->AddBars("XRP/USD", Timeframe::kH1, build_mr_bars(100));
    mixed_replay->AddBars("ETH/BTC", Timeframe::kH1, build_mr_bars(10));

    BacktestOptions mixed_opts;
    mixed_opts.paper = mixed_cfg->GetPaperOptions();
    mixed_opts.start = Hour(10);
    mixed_opts.end = Hour(25);
    auto mixed_res =
        run_configured_backtest(*mixed_cfg, mixed_replay, mixed_opts);
    ASSERT_OK(mixed_res);
    EXPECT_FALSE(mixed_res->summary.has_value());
    ASSERT_EQ(mixed_res->slots.size(), 2u);
    EXPECT_EQ(mixed_res->slots[0].quote_asset, "USD");
    EXPECT_EQ(mixed_res->slots[1].quote_asset, "BTC");
    EXPECT_GT(mixed_res->slots[0].fills, 0u);
    EXPECT_GT(mixed_res->slots[1].fills, 0u);
}

TEST(MultiSlotBacktestTest,
     CliFormatsSlotSummariesFillTagsEquityCsvAndLiveRunLocks) {
#ifdef KESTREL_TEST_APP_BIN
    const std::filesystem::path app(KESTREL_TEST_APP_BIN);
    ASSERT_TRUE(std::filesystem::exists(app))
        << "kestrel_app missing at " << app;

    struct TempDir {
        std::filesystem::path path;
        explicit TempDir(std::filesystem::path p) : path(std::move(p)) {
            std::filesystem::remove_all(path);
            std::filesystem::create_directories(path);
        }
        ~TempDir() {
            std::error_code err;
            std::filesystem::remove_all(path, err);
        }
    } dir(std::filesystem::temp_directory_path() /
          ("kestrel-msr-cli-" + std::to_string(::getpid())));

    MockBinanceLoopbackServer server;
    ASSERT_TRUE(server.Listening());
    const std::string base_url = server.BaseUrl();
    const std::string ws_base_url = server.WsBaseUrl();

    // 1. Shared-quote multi-slot `kestrel_app backtest` + `--equity-csv`.
    const auto multi_cfg_path = dir.path / "multi_bt.toml";
    {
        std::ofstream(multi_cfg_path)
            << "[general]\nprovider = \"binanceus\"\nmode = \"paper\"\n"
            << "[binanceus]\nrest_url = \"" << base_url << "\"\n"
            << "ws_url = \"" << ws_base_url << "/ws\"\n"
            << "ws_api_url = \"" << ws_base_url << "/ws-api\"\n"
            << "[paper]\ninitial_balances = { USD = \"20000\" }\n"
            << "maker_fee_bps = 10\ntaker_fee_bps = 10\nslippage_bps = 0\n"
            << "[risk]\nmax_total_notional = \"25000\"\n"
            << "max_order_notional = \"3000\"\n"
            << "[risk.btc_mr]\nmax_order_notional = \"8000\"\n"
            << "[[strategies]]\nlabel = \"btc_mr\"\n"
            << "strategy = \"mean_reversion\"\nsymbol = \"BTC/USD\"\n"
            << "timeframe = \"1h\"\nrsi_period = 3\noversold = 35\n"
            << "overbought = 65\nquantity = \"0.5\"\n"
            << "[[strategies]]\nlabel = \"eth_mr\"\n"
            << "strategy = \"mean_reversion\"\nsymbol = \"ETH/USD\"\n"
            << "timeframe = \"1h\"\nrsi_period = 3\noversold = 35\n"
            << "overbought = 65\nquantity = \"1.0\"\n"
            << "[[strategies]]\nstrategy = \"trend_ensemble\"\n"
            << "symbols = [\"SOL/USD\", \"ADA/USD\"]\ntimeframe = \"1h\"\n"
            << "lookbacks = [3]\nvol_bars = 3\ntarget_vol = \"5.0\"\n"
            << "allocation = \"4000\"\ninvest_fraction = \"0.90\"\n";
    }
    const auto csv_path = dir.path / "multi_equity.csv";
    const auto r_bt = RunCliSubprocess(
        app, std::vector<std::string>{
                 "--config", multi_cfg_path.string(), "backtest", "--from",
                 "2026-01-03T00:00:00Z", "--to", "2026-01-05T00:00:00Z",
                 "--equity-csv", csv_path.string()});
    ASSERT_FALSE(r_bt.timed_out) << r_bt.output;
    ASSERT_EQ(r_bt.exit_code, 0) << r_bt.output;

    EXPECT_NE(r_bt.output.find(" [btc_mr] BTC/USD "), std::string::npos)
        << r_bt.output;
    EXPECT_NE(r_bt.output.find(" [eth_mr] ETH/USD "), std::string::npos)
        << r_bt.output;
    EXPECT_TRUE(r_bt.output.find(" [trend_ensemble] SOL/USD ") !=
                    std::string::npos ||
                r_bt.output.find(" [trend_ensemble] ADA/USD ") !=
                    std::string::npos)
        << r_bt.output;

    const auto pos_sum = r_bt.output.find("summary (USD)");
    const auto pos_s0 =
        r_bt.output.find("slot btc_mr (mean_reversion, USD)", pos_sum);
    const auto pos_s1 =
        r_bt.output.find("slot eth_mr (mean_reversion, USD)", pos_s0);
    const auto pos_s2 = r_bt.output.find(
        "slot trend_ensemble (trend_ensemble, USD, allocation 4000)", pos_s1);
    ASSERT_NE(pos_sum, std::string::npos) << r_bt.output;
    ASSERT_NE(pos_s0, std::string::npos) << r_bt.output;
    ASSERT_NE(pos_s1, std::string::npos) << r_bt.output;
    ASSERT_NE(pos_s2, std::string::npos) << r_bt.output;
    EXPECT_NE(r_bt.output.find("on allocation)", pos_s2), std::string::npos)
        << r_bt.output;

    ASSERT_TRUE(std::filesystem::exists(csv_path));
    {
        std::ifstream cf(csv_path);
        std::vector<std::string> lines;
        for (std::string ln; std::getline(cf, ln);) {
            if (!ln.empty()) {
                lines.push_back(ln);
            }
        }
        ASSERT_GE(lines.size(), 3u);
        EXPECT_TRUE(lines[0].starts_with("time,equity,hold_equity"))
            << lines[0];
        for (const char* col :
             {"mark BTC/USD,held BTC", "mark ETH/USD,held ETH",
              "mark SOL/USD,held SOL", "mark ADA/USD,held ADA"}) {
            EXPECT_NE(lines[0].find(col), std::string::npos) << lines[0];
        }
    }

    // 2. Mixed-quote multi-slot `kestrel_app backtest` (USD + BTC): combined
    // summary unavailable, per-slot single-quote summaries still printed.
    const auto mixed_cfg_path = dir.path / "mixed_bt.toml";
    {
        std::ofstream(mixed_cfg_path)
            << "[general]\nprovider = \"binanceus\"\nmode = \"paper\"\n"
            << "[binanceus]\nrest_url = \"" << base_url << "\"\n"
            << "ws_url = \"" << ws_base_url << "/ws\"\n"
            << "ws_api_url = \"" << ws_base_url << "/ws-api\"\n"
            << "[paper]\ninitial_balances = { USD = \"15000\", BTC = \"5\" }\n"
            << "slippage_bps = 0\n"
            << "[[strategies]]\nlabel = \"usd_mr\"\n"
            << "strategy = \"mean_reversion\"\nsymbol = \"XRP/USD\"\n"
            << "timeframe = \"1h\"\nrsi_period = 3\noversold = 35\n"
            << "overbought = 65\nquantity = \"0.5\"\n"
            << "[[strategies]]\nlabel = \"btc_mr_pair\"\n"
            << "strategy = \"mean_reversion\"\nsymbol = \"ETH/BTC\"\n"
            << "timeframe = \"1h\"\nrsi_period = 3\noversold = 35\n"
            << "overbought = 65\nquantity = \"1.0\"\n";
    }
    const auto r_mixed = RunCliSubprocess(
        app, std::vector<std::string>{
                 "--config", mixed_cfg_path.string(), "backtest", "--from",
                 "2026-01-03T00:00:00Z", "--to", "2026-01-05T00:00:00Z"});
    ASSERT_FALSE(r_mixed.timed_out) << r_mixed.output;
    ASSERT_EQ(r_mixed.exit_code, 0) << r_mixed.output;
    const auto pos_unavail = r_mixed.output.find("summary: unavailable:");
    const auto pos_usd =
        r_mixed.output.find("slot usd_mr (mean_reversion, USD)", pos_unavail);
    const auto pos_btc = r_mixed.output.find(
        "slot btc_mr_pair (mean_reversion, BTC)", pos_usd);
    ASSERT_NE(pos_unavail, std::string::npos) << r_mixed.output;
    ASSERT_NE(pos_usd, std::string::npos) << r_mixed.output;
    ASSERT_NE(pos_btc, std::string::npos) << r_mixed.output;

    // 3. Multi-slot `kestrel_app run` LiveRunLock parity via
    // KESTREL_RUN_LOCK_DIR: locks active union U = {BTC/USD, ETH/USD} and its
    // pair bases, while untraded DOGE/USD in `[general] symbols \ U` does not
    // conflict. All REST and WebSocket URLs point at loopback so the child can
    // never touch the public internet, and RunCliSubprocess enforces a hard
    // 10s SIGKILL deadline.
    const auto lock_dir = dir.path / "locks";
    const std::string live_lock_toml =
        "[general]\nprovider = \"binanceus\"\nmode = \"live\"\n"
        "symbols = [\"BTC/USD\", \"ETH/USD\", \"DOGE/USD\"]\n"
        "[binanceus]\nrest_url = \"" +
        base_url + "\"\nws_url = \"" + ws_base_url +
        "/ws\"\nws_api_url = \"" + ws_base_url +
        "/ws-api\"\n"
        "[risk]\nmax_order_notional = \"1000\"\n"
        "[[strategies]]\nlabel = \"btc_mr\"\nstrategy = \"mean_reversion\"\n"
        "symbol = \"BTC/USD\"\ntimeframe = \"1h\"\nquantity = \"0.1\"\n"
        "[[strategies]]\nlabel = \"eth_mr\"\nstrategy = \"mean_reversion\"\n"
        "symbol = \"ETH/USD\"\ntimeframe = \"1h\"\nquantity = \"0.1\"\n";
    const auto live_cfg_path = dir.path / "live_lock.toml";
    {
        std::ofstream(live_cfg_path) << live_lock_toml;
    }
    const std::map<std::string, std::string> live_env{
        {"KESTREL_BINANCEUS_API_KEY", "lock-test-key"},
        {"KESTREL_BINANCEUS_API_SECRET", "lock-test-secret"},
        {"KESTREL_RUN_LOCK_DIR", lock_dir.string()}};
    auto parsed_live = config::BinanceUSConfiguration::Parse(
        live_lock_toml, NoBtEnv(live_env));
    ASSERT_OK(parsed_live);

    // 3a. Active symbol BTC/USD in U locked -> run refuses with lock conflict.
    {
        auto held = AcquireLiveRunLock("external_probe", *parsed_live,
                                       std::vector<types::Symbol>{"BTC/USD"},
                                       lock_dir);
        ASSERT_OK(held);
        const auto r_sym = RunCliSubprocess(
            app, std::vector<std::string>{"--config", live_cfg_path.string(),
                                          "run"},
            live_env);
        ASSERT_FALSE(r_sym.timed_out) << r_sym.output;
        EXPECT_EQ(r_sym.exit_code, 1) << r_sym.output;
        EXPECT_NE(r_sym.output.find("another live run is already active"),
                  std::string::npos)
            << r_sym.output;
    }

    // 3b. Active pair base BTC (via BTC/USDT) locked -> run refuses with lock
    // conflict.
    {
        auto held = AcquireLiveRunLock("external_probe", *parsed_live,
                                       std::vector<types::Symbol>{"BTC/USDT"},
                                       lock_dir);
        ASSERT_OK(held);
        const auto r_base = RunCliSubprocess(
            app, std::vector<std::string>{"--config", live_cfg_path.string(),
                                          "run"},
            live_env);
        ASSERT_FALSE(r_base.timed_out) << r_base.output;
        EXPECT_EQ(r_base.exit_code, 1) << r_base.output;
        EXPECT_NE(r_base.output.find("another live run is already active"),
                  std::string::npos)
            << r_base.output;
    }

    // 3c. Untraded DOGE/USD in `[general] symbols \ U` locked -> passes
    // AcquireLiveRunLock without conflict (then stops cleanly at missing
    // live strategy-state database).
    {
        auto held = AcquireLiveRunLock("external_probe", *parsed_live,
                                       std::vector<types::Symbol>{"DOGE/USD"},
                                       lock_dir);
        ASSERT_OK(held);
        const auto r_doge = RunCliSubprocess(
            app, std::vector<std::string>{"--config", live_cfg_path.string(),
                                          "run"},
            live_env);
        ASSERT_FALSE(r_doge.timed_out) << r_doge.output;
        EXPECT_EQ(r_doge.exit_code, 1) << r_doge.output;
        EXPECT_EQ(r_doge.output.find("another live run is already active"),
                  std::string::npos)
            << r_doge.output;
        EXPECT_NE(r_doge.output.find("strategy state"), std::string::npos)
            << r_doge.output;
    }
#else
    GTEST_SKIP() << "built with KESTREL_BUILD_APP=OFF";
#endif
}

}  // namespace
