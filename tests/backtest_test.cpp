#include "kestrel/backtest/backtest.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <tuple>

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

}  // namespace
