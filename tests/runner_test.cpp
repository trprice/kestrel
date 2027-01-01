#include "kestrel/strategy/runner.hpp"

#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <tuple>

#include "binanceus_trading_test_support.hpp"
#include "error_lines.hpp"
#include "kestrel/config/configuration.hpp"
#include "kestrel/data/schwab_auth.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/strategy/breakout.hpp"
#include "kestrel/strategy/market_maker.hpp"
#include "kestrel/strategy/momentum_rotation.hpp"
#include "kestrel/strategy/single_order_position.hpp"
#include "kestrel/strategy/spot_book.hpp"
#include "kestrel/strategy/trend_ensemble.hpp"
#include "kestrel/trading/binanceus_trading_venue.hpp"
#include "kestrel/trading/client_order_id.hpp"
#include "kestrel/trading/kraken_trading_venue.hpp"
#include "kestrel/trading/paper_trading_venue.hpp"
#include "kestrel/trading/schwab_trading_venue.hpp"
#include "kestrel/util/notice.hpp"
#include "kestrel/util/url.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::RecordingVenue;
using strategy::Requirements;
using types::ErrorCategory;
using types::Timeframe;

constexpr const char* kSymbol = "BTC/USD";

types::Timestamp Hour(int h) { return types::FromEpochSeconds(h * 3600); }

types::Bar BarAt(int hour) {
    types::Bar bar;
    bar.open_time = Hour(hour);
    bar.open = bar.high = bar.low = bar.close = types::Decimal::FromInt(hour);
    return bar;
}

class FakeDataSource : public data::DataSource {
   public:
    // Like the real ones, closes on Stop() or destruction, once.
    class Sub : public data::Subscription {
       public:
        explicit Sub(std::atomic<int>& stops) : mStops(stops) {}
        ~Sub() override { Stop(); }
        void Stop() override {
            if (!mStopped.exchange(true)) {
                ++mStops;
            }
        }

       private:
        std::atomic<int>& mStops;
        std::atomic<bool> mStopped{false};
    };

    std::string_view Name() const override { return "fake"; }

    types::Result<std::vector<types::Bar>> GetBars(
        const types::Symbol& sym, Timeframe tf, types::Timestamp start,
        types::Timestamp end) override {
        get_bars_calls.emplace_back(sym, tf);
        if (fail_get_bars) {
            return types::MakeError(ErrorCategory::kNetwork, "down");
        }
        if (not_found_bar_symbols.contains(sym)) {
            return types::MakeError(ErrorCategory::kNotFound, "unknown pair");
        }
        get_bars_ranges.emplace_back(start, end);
        const auto by_sym = bars_by_symbol.find({sym, tf});
        const auto by_tf = bars_by_timeframe.find(tf);
        const auto& source = by_sym != bars_by_symbol.end()
                                 ? by_sym->second
                                 : by_tf != bars_by_timeframe.end()
                                       ? by_tf->second
                                       : history;
        std::vector<types::Bar> out;
        for (const auto& bar : source) {
            if (bar.open_time >= start && bar.open_time < end) {
                out.push_back(bar);
            }
        }
        return out;
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamQuotes(
        const std::vector<std::string>&, data::QuoteCallback cb) override {
        if (fail_stream_quotes) {
            return types::MakeError(ErrorCategory::kNetwork, "no quotes");
        }
        quote_callback = std::move(cb);
        if (quote_on_subscribe) {
            quote_callback(*quote_on_subscribe);
        }
        return std::unique_ptr<data::Subscription>(new Sub(stops));
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamBars(
        const std::vector<std::string>&, Timeframe,
        data::BarCallback cb) override {
        if (fail_stream_bars) {
            return types::MakeError(ErrorCategory::kNotImplemented, "no");
        }
        bar_callback = std::move(cb);
        return std::unique_ptr<data::Subscription>(new Sub(stops));
    }
    types::Result<types::SymbolInfo> GetSymbolInfo(
        const types::Symbol&) override {
        if (unknown_symbol) {
            return types::MakeError(ErrorCategory::kNotFound, "none");
        }
        return types::SymbolInfo{kSymbol,
                                 types::Decimal(1, 2),
                                 types::Decimal(1, 3),
                                 types::Decimal(1, 3),
                                 {}};
    }

    void Close(int hour) { bar_callback(kSymbol, Timeframe::kH1, BarAt(hour)); }
    std::shared_ptr<const types::MarketHours> Hours() const override {
        return hours;
    }

    bool fail_get_bars = false;
    bool fail_stream_bars = false;
    bool fail_stream_quotes = false;
    bool unknown_symbol = false;
    std::vector<types::Bar> history;
    std::map<Timeframe, std::vector<types::Bar>> bars_by_timeframe;
    std::map<std::pair<types::Symbol, Timeframe>, std::vector<types::Bar>>
        bars_by_symbol;
    std::set<types::Symbol> not_found_bar_symbols;
    std::vector<std::pair<types::Symbol, Timeframe>> get_bars_calls;
    std::optional<types::Quote> quote_on_subscribe;
    std::shared_ptr<const types::MarketHours> hours =
        types::MarketHours::AlwaysOpen();
    std::vector<std::pair<types::Timestamp, types::Timestamp>> get_bars_ranges;
    data::BarCallback bar_callback;
    data::QuoteCallback quote_callback;
    std::atomic<int> stops{0};
};

// Records what the runner does; only the runner thread touches it until the
// test has joined that thread.
class RecordingStrategy : public strategy::Strategy {
   public:
    std::string_view Name() const override { return "recording"; }
    Requirements Needs() const override { return requirements; }

    void OnStart(strategy::Context& context) override {
        start_context = &context;
        if (track_on_start) {
            context.TrackOrder(*track_on_start);
        }
        if (oco_on_start) {
            types::OcoRequest oco;
            oco.symbol = kSymbol;
            oco.side = start_side;
            oco.quantity = types::Decimal::FromInt(1);
            oco.limit_price = types::Decimal::FromInt(10);
            oco.stop_price = types::Decimal::FromInt(2);
            oco_placed = context.Venue().PlaceOco(oco).has_value();
        }
        for (int i = 0; i < orders_on_start; ++i) {
            types::OrderRequest request;
            request.symbol = kSymbol;
            request.side = start_side;
            request.type = types::OrderType::kLimit;
            request.quantity = types::Decimal::FromInt(1);
            request.limit_price = types::Decimal::FromInt(10);
            (void)context.Venue().PlaceOrder(request);
        }
        auto bars = context.Bars(kSymbol, Timeframe::kH1);
        for (const auto& bar : bars) {
            start_window.push_back(bar.open_time);
        }
        started.set_value();
    }
    void OnBar(strategy::Context& context, const types::Symbol&, Timeframe tf,
               const types::Bar& bar) override {
        if (throw_on_bar && bars.empty()) {
            bars.push_back(bar.open_time);  // count it, then fail
            throw std::runtime_error("boom");
        }
        bars.push_back(bar.open_time);
        window_sizes.push_back(context.Bars(kSymbol, tf).size());
    }
    void OnQuote(strategy::Context&, const types::Quote& quote) override {
        quotes.push_back(quote.symbol);
        full_quotes.push_back(quote);
        if (on_quote) {
            on_quote();
        }
    }
    void OnFill(strategy::Context&, const types::Fill& fill) override {
        fills.push_back(fill.fill_id);
        if (on_fill) {
            on_fill();
        }
        if (throw_on_fill) {
            throw std::runtime_error("boom");
        }
    }
    void OnOrderUpdate(strategy::Context&,
                       const types::OrderStatus& status) override {
        updates.emplace_back(status.order_id, status.state,
                             status.filled_quantity);
        if (on_order_update) {
            on_order_update();
        }
    }
    void OnTimer(strategy::Context& context) override {
        timers.push_back(context.Now());
        if (on_timer) {
            on_timer();
        }
    }
    void OnStop(strategy::Context&) override { stopped = true; }
    std::optional<std::map<types::Symbol, types::Decimal>> HeldPositions()
        const override {
        return held;
    }
    std::map<types::Symbol, types::Decimal> AdoptedPositions() const override {
        return adopted;
    }
    bool MayAdopt() const override { return !adopted.empty(); }

    Requirements requirements;
    // What HeldPositions reports (the strategy's own count); nullopt for none.
    std::optional<std::map<types::Symbol, types::Decimal>> held;
    // What AdoptedPositions reports (what adopt_holdings took over).
    std::map<types::Symbol, types::Decimal> adopted;
    types::Side start_side = types::Side::kBuy;  // of orders_on_start
    bool oco_on_start = false;  // one OCO of start_side in OnStart, first
    bool oco_placed = false;
    std::vector<types::Timestamp> timers;
    std::function<void()> on_timer;
    bool throw_on_bar = false;
    bool throw_on_fill = false;
    strategy::Context* start_context = nullptr;  // from OnStart
    int orders_on_start = 0;
    std::optional<types::OrderStatus> track_on_start;
    std::function<void()> on_quote;         // after a quote is recorded
    std::function<void()> on_fill;          // after a fill is recorded
    std::function<void()> on_order_update;  // after an order update is recorded
    std::vector<std::tuple<std::string, types::OrderState, types::Decimal>>
        updates;
    std::vector<std::string> fills;
    std::promise<void> started;
    std::vector<types::Timestamp> start_window;
    std::vector<types::Timestamp> bars;
    std::vector<std::size_t> window_sizes;
    std::vector<types::Symbol> quotes;
    std::vector<types::Quote> full_quotes;
    bool stopped = false;
};

class RunnerTest : public ::testing::Test {
   protected:
    RunnerTest() {
        for (int h = 0; h <= 10; ++h) {
            data->history.push_back(BarAt(h));
        }
        strategy_owner = std::make_unique<RecordingStrategy>();
        strategy = strategy_owner.get();
        strategy->requirements.symbols = {kSymbol};
        strategy->requirements.bar_timeframes = {Timeframe::kH1};
        strategy->requirements.warmup_bars = 3;
    }

    ~RunnerTest() override {
        if (thread.joinable()) {
            runner->Stop();
            thread.join();
        }
    }

    // The clock is at hour 5, so the warmup sees hours 0-4.
    void Build() {
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(strategy_owner), options,
            [] { return Hour(5); });
    }

    // Runs the runner on its own thread and returns once OnStart has run, so
    // the stream callbacks are set.
    void Start() {
        Build();
        auto started = strategy->started.get_future();
        thread = std::thread([this] { result = runner->Run(); });
        started.wait();
    }

    void Finish() {
        runner->Stop();
        thread.join();
    }

    strategy::RunnerOptions options;
    std::shared_ptr<FakeDataSource> data = std::make_shared<FakeDataSource>();
    std::shared_ptr<RecordingVenue> venue = std::make_shared<RecordingVenue>();
    std::unique_ptr<RecordingStrategy> strategy_owner;
    RecordingStrategy* strategy = nullptr;
    std::unique_ptr<strategy::Runner> runner;
    std::thread thread;
    types::Result<void> result;
};

TEST_F(RunnerTest, LoadsTheNewestWarmupBarsBeforeOnStart) {
    Start();
    Finish();
    ASSERT_OK(result);
    EXPECT_EQ(strategy->start_window,
              (std::vector<types::Timestamp>{Hour(2), Hour(3), Hour(4)}));
}

TEST_F(RunnerTest, DeliversBarsInOrderWithABoundedWindow) {
    Start();
    data->Close(5);
    data->Close(6);
    Finish();
    EXPECT_EQ(strategy->bars,
              (std::vector<types::Timestamp>{Hour(5), Hour(6)}));
    EXPECT_EQ(strategy->window_sizes, (std::vector<std::size_t>{3, 3}));
    EXPECT_TRUE(strategy->stopped);
}

TEST_F(RunnerTest, DropsBarsItHasAlreadySeen) {
    Start();
    data->Close(5);
    data->Close(5);  // reconnect duplicate
    data->Close(4);  // already in the warmup window
    data->Close(6);
    Finish();
    EXPECT_EQ(strategy->bars,
              (std::vector<types::Timestamp>{Hour(5), Hour(6)}));
}

TEST_F(RunnerTest, BackfillsBarsMissedWhileDisconnected) {
    Start();
    data->Close(8);  // hours 5-7 closed while the stream was down
    Finish();
    EXPECT_EQ(strategy->bars, (std::vector<types::Timestamp>{
                                  Hour(5), Hour(6), Hour(7), Hour(8)}));
    ASSERT_EQ(data->get_bars_ranges.size(), 2u);  // warmup, then the gap
    EXPECT_EQ(data->get_bars_ranges[1].first, Hour(5));
    EXPECT_EQ(data->get_bars_ranges[1].second, Hour(8));
}

// The close of a bar missed in a disconnect is no price for a loss limit now:
// the market has moved on since.
TEST_F(RunnerTest, ABackfilledBarsCloseIsNotTheCurrentPrice) {
    using kestrel::testing::D;
    options.fill_poll_interval = std::chrono::milliseconds(0);
    options.risk = trading::RiskLimits{};
    options.risk->max_loss_per_position = D("1.5");
    options.risk->watch_interval = std::chrono::milliseconds(0);
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("2")}};
    data->history[6].close = D("1");  // a dip, while the stream was down
    Build();                          // the warmup's newest close is 4
    ASSERT_OK(runner->Begin());
    data->Close(8);
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->bars.size(), 4u);
    EXPECT_TRUE(venue->orders.empty());
    runner->End();
}

// A market open from 00:00 to 06:00 UTC on 1970-01-01 only.
class MorningCalendar : public types::TradingCalendar {
   public:
    std::optional<types::TradingDay> On(
        std::chrono::year_month_day date) const override {
        if (date != std::chrono::year_month_day{std::chrono::sys_days{}}) {
            return std::nullopt;
        }
        return types::TradingDay{Hour(0), Hour(0), Hour(6), Hour(6)};
    }
    std::chrono::year_month_day DateAt(types::Timestamp t) const override {
        return std::chrono::year_month_day{
            std::chrono::floor<std::chrono::days>(t)};
    }
};

// Bars past max_queued_bars are dropped, and the backfill fetches them once
// the next bar shows the gap.
TEST_F(RunnerTest, ABarPastTheQueueLimitIsDroppedThenBackfilled) {
    options.max_queued_bars = 2;
    Build();
    ASSERT_OK(runner->Begin());
    for (int h = 5; h <= 8; ++h) {
        data->Close(h);  // 7 and 8 find the queue full
    }
    EXPECT_EQ(runner->DroppedBars(), 2u);
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->bars,
              (std::vector<types::Timestamp>{Hour(5), Hour(6)}));
    data->Close(9);
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->bars,
              (std::vector<types::Timestamp>{Hour(5), Hour(6), Hour(7), Hour(8),
                                             Hour(9)}));
    runner->End();
}

TEST_F(RunnerTest, ZeroQueuedBarsMeansNoLimit) {
    options.max_queued_bars = 0;
    Build();
    ASSERT_OK(runner->Begin());
    for (int h = 5; h <= 9; ++h) {
        data->Close(h);
    }
    EXPECT_EQ(runner->DroppedBars(), 0u);
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->bars.size(), 5u);
    runner->End();
}

TEST_F(RunnerTest, DoesNotBackfillAGapThatIsAllClosedTime) {
    data->hours = std::make_shared<types::MarketHours>(
        std::make_shared<MorningCalendar>(), false);
    Start();
    data->Close(5);
    data->Close(8);  // hours 6 and 7: the market was closed
    Finish();
    EXPECT_EQ(strategy->bars,
              (std::vector<types::Timestamp>{Hour(5), Hour(8)}));
    EXPECT_EQ(data->get_bars_ranges.size(), 1u);  // the warmup only
}

TEST_F(RunnerTest, AnUnknownSymbolStopsTheRunBeforeItStarts) {
    data->unknown_symbol = true;
    Build();
    auto begun = runner->Begin();
    ASSERT_FALSE(begun.has_value());
    EXPECT_EQ(begun.error().category, ErrorCategory::kNotFound);
    EXPECT_NE(begun.error().message.find(kSymbol), std::string::npos);
    EXPECT_EQ(venue->cancel_all_calls, 0);  // the account was not touched
    EXPECT_TRUE(data->get_bars_ranges.empty());
}

TEST_F(RunnerTest, StillDeliversTheBarWhenBackfillFails) {
    Start();
    data->fail_get_bars = true;
    data->Close(8);
    Finish();
    EXPECT_EQ(strategy->bars, std::vector<types::Timestamp>{Hour(8)});
}

TEST_F(RunnerTest, DeliversQuotesOnlyWhenAskedFor) {
    strategy->requirements.quotes = true;
    Start();
    types::Quote quote;
    quote.symbol = kSymbol;
    data->quote_callback(quote);
    Finish();
    EXPECT_EQ(strategy->quotes, std::vector<types::Symbol>{kSymbol});
}

TEST_F(RunnerTest, ConflatesQueuedQuotesPerSymbol) {
    strategy->requirements.quotes = true;
    Build();
    ASSERT_OK(runner->Begin());

    auto quote = [](const char* symbol, int second) {
        types::Quote q;
        q.symbol = symbol;
        q.received_time = types::FromEpochSeconds(second);
        return q;
    };
    types::Quote first = quote(kSymbol, 1);
    first.bid = types::Decimal::FromInt(100);
    first.ask = types::Decimal::FromInt(102);
    types::Quote second = quote(kSymbol, 2);
    second.bid = types::Decimal::FromInt(101);  // no ask: keeps the first's
    types::Quote third = quote(kSymbol, 3);
    third.last = types::Decimal::FromInt(101);
    types::Quote other = quote("ETH/USD", 2);
    other.bid = types::Decimal::FromInt(5);

    data->quote_callback(first);
    data->quote_callback(other);
    data->quote_callback(second);
    data->quote_callback(third);
    EXPECT_EQ(runner->ConflatedQuotes(), 2u);

    EXPECT_TRUE(runner->Drain());
    // One quote per symbol, in the order the symbols first arrived.
    ASSERT_EQ(strategy->full_quotes.size(), 2u);
    const auto& merged = strategy->full_quotes[0];
    EXPECT_EQ(merged.symbol, kSymbol);
    EXPECT_EQ(merged.received_time, types::FromEpochSeconds(3));
    EXPECT_EQ(merged.bid, types::Decimal::FromInt(101));
    EXPECT_EQ(merged.ask, types::Decimal::FromInt(102));
    EXPECT_EQ(merged.last, types::Decimal::FromInt(101));
    EXPECT_EQ(strategy->full_quotes[1].symbol, "ETH/USD");

    // Once delivered, the next quote starts afresh rather than merging into
    // the old one.
    types::Quote later = quote(kSymbol, 9);
    later.bid = types::Decimal::FromInt(50);
    data->quote_callback(later);
    EXPECT_TRUE(runner->Drain());
    ASSERT_EQ(strategy->full_quotes.size(), 3u);
    EXPECT_EQ(strategy->full_quotes[2].bid, types::Decimal::FromInt(50));
    EXPECT_FALSE(strategy->full_quotes[2].ask);
    EXPECT_EQ(runner->ConflatedQuotes(), 2u);
    runner->End();
}

types::OrderStatus StatusOf(const char* id, types::OrderState state,
                            int filled = 0) {
    types::OrderStatus status;
    status.order_id = id;
    status.state = state;
    status.quantity = types::Decimal::FromInt(1);
    status.filled_quantity = types::Decimal::FromInt(filled);
    return status;
}

using Update = std::tuple<std::string, types::OrderState, types::Decimal>;

TEST_F(RunnerTest, ReportsAnOrderRejectedAfterItWasAccepted) {
    strategy->orders_on_start = 1;  // acknowledged as kNew: "order-1"
    Build();
    ASSERT_OK(runner->Begin());

    // Still resting: nothing to report.
    venue->open_orders = {StatusOf("order-1", types::OrderState::kNew)};
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->updates.empty());

    // It leaves the open list, and the venue says why.
    venue->open_orders.clear();
    venue->order_states["order-1"] =
        StatusOf("order-1", types::OrderState::kRejected);
    EXPECT_TRUE(runner->Drain());
    ASSERT_EQ(strategy->updates.size(), 1u);
    EXPECT_EQ(strategy->updates[0],
              Update("order-1", types::OrderState::kRejected,
                     types::Decimal::FromInt(0)));

    // A closed order is not looked at again.
    const int lookups = venue->get_order_calls;
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(venue->get_order_calls, lookups);
    EXPECT_EQ(strategy->updates.size(), 1u);
    runner->End();
}

TEST_F(RunnerTest, ReportsPartialFillsThenTheFinalState) {
    strategy->orders_on_start = 1;
    Build();
    ASSERT_OK(runner->Begin());

    venue->open_orders = {
        StatusOf("order-1", types::OrderState::kPartiallyFilled, 0)};
    venue->open_orders[0].filled_quantity = types::Decimal(5, 1);
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(runner->Drain());  // unchanged: not reported again
    ASSERT_EQ(strategy->updates.size(), 1u);
    EXPECT_EQ(std::get<1>(strategy->updates[0]),
              types::OrderState::kPartiallyFilled);
    EXPECT_EQ(std::get<2>(strategy->updates[0]), types::Decimal(5, 1));

    venue->open_orders.clear();
    venue->order_states["order-1"] =
        StatusOf("order-1", types::OrderState::kFilled, 1);
    EXPECT_TRUE(runner->Drain());
    ASSERT_EQ(strategy->updates.size(), 2u);
    EXPECT_EQ(std::get<1>(strategy->updates[1]), types::OrderState::kFilled);
    runner->End();
}

TEST_F(RunnerTest, DoesNotReportAnOrderThatWasAlreadyClosedWhenAcknowledged) {
    strategy->orders_on_start = 1;
    venue->ack_state = types::OrderState::kRejected;
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->updates.empty());
    EXPECT_EQ(venue->get_order_calls, 0);
    runner->End();
}

TEST_F(RunnerTest, GivesUpOnAnOrderTheVenueDoesNotKnow) {
    using Level = strategy::LogContext::Level;
    std::vector<std::pair<Level, std::string>> logs;
    options.log = strategy::LogContext(
        "", [&](Level level, std::string_view line) {
            logs.emplace_back(level, std::string(line));
        });
    strategy->orders_on_start = 1;
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());  // poll 1: warn, keep tracking
    EXPECT_EQ(venue->get_order_calls, 1);
    EXPECT_TRUE(strategy->updates.empty());
    EXPECT_TRUE(runner->Drain());  // poll 2: warn, keep tracking
    EXPECT_EQ(venue->get_order_calls, 2);
    EXPECT_TRUE(strategy->updates.empty());
    EXPECT_TRUE(runner->Drain());  // poll 3: error + terminal kExpired update
    EXPECT_EQ(venue->get_order_calls, 3);
    ASSERT_EQ(strategy->updates.size(), 1u);
    EXPECT_EQ(strategy->updates[0],
              Update("order-1", types::OrderState::kExpired,
                     types::Decimal::FromInt(0)));
    EXPECT_TRUE(runner->Drain());  // poll 4: ended, not asked again
    EXPECT_EQ(venue->get_order_calls, 3);
    EXPECT_EQ(strategy->updates.size(), 1u);
    runner->End();

    const auto errors = std::ranges::count_if(logs, [](const auto& e) {
        return e.first == Level::kError &&
               e.second.find("not found on the venue") != std::string::npos;
    });
    EXPECT_EQ(errors, 1);
}

TEST_F(RunnerTest, RetriesAnOrderLookupThatFailedForOtherReasons) {
    strategy->orders_on_start = 1;
    Build();
    ASSERT_OK(runner->Begin());
    venue->fail_reads = true;  // GetOpenOrders fails
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->updates.empty());

    venue->fail_reads = false;
    venue->order_states["order-1"] =
        StatusOf("order-1", types::OrderState::kCancelled);
    EXPECT_TRUE(runner->Drain());
    ASSERT_EQ(strategy->updates.size(), 1u);
    EXPECT_EQ(std::get<1>(strategy->updates[0]), types::OrderState::kCancelled);
    runner->End();
}

TEST_F(RunnerTest, DoesNotAskAboutOrdersWhenThereAreNone) {
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(venue->get_order_calls, 0);
    runner->End();
}

TEST_F(RunnerTest, DoesNotSubscribeToQuotesNobodyWants) {
    Start();
    Finish();
    EXPECT_FALSE(data->quote_callback);
}

// CancelAll frees only what the venue says it cancelled: an order it left
// open keeps its cash reserved.
TEST_F(RunnerTest, CancelAllKeepsTheReserveOfAnOrderLeftOpen) {
    strategy->orders_on_start = 2;  // limit buys of 1 @ 10: order-1, order-2
    venue->balances = {types::Balance{"USD", types::Decimal::FromInt(1000),
                                      types::Decimal::FromInt(1000), {}}};
    Build();
    ASSERT_OK(runner->Begin());
    ASSERT_NE(strategy->start_context, nullptr);
    auto& scoped = strategy->start_context->Venue();
    venue->cancel_all_result = {"order-1"};  // order-2 stays open
    ASSERT_OK(scoped.CancelAll());
    auto bals = scoped.GetBalances();
    ASSERT_OK(bals);
    ASSERT_EQ(bals->size(), 1u);
    EXPECT_EQ((*bals)[0].available, types::Decimal::FromInt(990));
    runner->End();
}

// A hook that throws in `run` faults the strategy, even the only one: no more
// of its hooks run, its open entries are cancelled, its venue refuses new
// orders, and the run itself carries on to a clean stop (no OnStop).
TEST_F(RunnerTest, FaultsAStrategyWhoseHookThrows) {
    strategy->throw_on_bar = true;
    strategy->orders_on_start = 1;  // a resting limit buy entry: "order-1"
    Build();
    ASSERT_OK(runner->Begin());
    venue->open_orders = {StatusOf("order-1", types::OrderState::kNew)};
    venue->open_orders[0].symbol = kSymbol;
    venue->open_orders[0].side = types::Side::kBuy;

    data->Close(5);  // throws
    EXPECT_TRUE(runner->Drain());
    data->Close(6);  // not delivered
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->bars, (std::vector<types::Timestamp>{Hour(5)}));
    EXPECT_EQ(venue->cancels, (std::vector<std::string>{"order-1"}));

    ASSERT_NE(strategy->start_context, nullptr);
    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.quantity = types::Decimal::FromInt(1);
    const int attempts = venue->attempts;
    auto placed = strategy->start_context->Venue().PlaceOrder(buy);
    ASSERT_FALSE(placed);
    EXPECT_EQ(placed.error().category, ErrorCategory::kRejected);
    EXPECT_NE(placed.error().message.find("halted"), std::string::npos);
    EXPECT_EQ(venue->attempts, attempts);

    runner->End();
    EXPECT_FALSE(strategy->stopped);
}

// With a risk gate, the faulted strategy's symbols are halted there too.
TEST_F(RunnerTest, FaultingAStrategyHaltsItsSymbolsAtTheRiskGate) {
    options.risk = trading::RiskLimits{};
    strategy->throw_on_bar = true;
    Build();
    ASSERT_OK(runner->Begin());
    data->Close(5);
    EXPECT_TRUE(runner->Drain());

    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.quantity = types::Decimal::FromInt(1);
    auto r = runner->RiskGate()->PlaceOrder(buy);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().category, ErrorCategory::kRejected);
    runner->End();
}

TEST_F(RunnerTest, StopEndsTheStreamsAndCallsOnStop) {
    strategy->requirements.quotes = true;
    Start();
    Finish();
    ASSERT_OK(result);
    EXPECT_EQ(data->stops.load(), 2);  // bars and quotes
    EXPECT_TRUE(strategy->stopped);
}

types::Fill FillAt(const char* id, int hour) {
    types::Fill fill;
    fill.fill_id = id;
    fill.symbol = kSymbol;
    fill.price = types::Decimal::FromInt(100);
    fill.quantity = types::Decimal::FromInt(1);
    fill.time = Hour(hour);
    return fill;
}

TEST_F(RunnerTest, PollsForFillsAndDeliversEachOnce) {
    venue->fills = {FillAt("old", 3), FillAt("f1", 6), FillAt("f2", 6)};
    options.fill_poll_interval = std::chrono::milliseconds(2);
    Start();
    // Several polls, each of which sees f1 and f2 again.
    for (int i = 0; i < 1000 && venue->get_fills_calls < 5; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_GE(venue->get_fills_calls, 5);
    Finish();
    // "old" predates the start of the run.
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"f1", "f2"}));
}

TEST_F(RunnerTest, DoesNotPollWhenIntervalIsZero) {
    venue->fills = {FillAt("f1", 6)};
    options.fill_poll_interval = std::chrono::milliseconds(0);
    Start();
    data->Close(5);  // events still flow
    Finish();
    EXPECT_EQ(venue->get_fills_calls, 0);
    EXPECT_TRUE(strategy->fills.empty());
}

types::Fill FillAtMinute(const char* id, int minutes_after_start) {
    types::Fill fill = FillAt(id, 5);
    fill.time += std::chrono::minutes(minutes_after_start);
    return fill;
}

trading::ExecutionUpdate Pushed(const types::Fill& fill) {
    return trading::ExecutionUpdate{fill, std::nullopt};
}

TEST_F(RunnerTest, DeliversPushedFillsWithoutPolling) {
    venue->pushes = true;
    options.fill_poll_interval = std::chrono::milliseconds(1);
    options.fill_backstop_interval = std::chrono::milliseconds(0);
    Start();
    venue->Push(Pushed(FillAtMinute("f1", 1)));
    venue->Push(Pushed(FillAtMinute("f2", 2)));
    Finish();
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"f1", "f2"}));
    EXPECT_EQ(venue->get_fills_calls, 0);  // the 1 ms poll is not used
    EXPECT_EQ(venue->push_stops.load(), 1);
}

TEST_F(RunnerTest,
       UnconfirmedStreamPollsAtFastFillPollIntervalInsteadOfBackstop) {
    struct SyncedPushVenue : RecordingVenue {
        std::mutex mu;
        types::Result<std::vector<types::OrderStatus>> GetOpenOrders()
            override {
            std::lock_guard lock(mu);
            return RecordingVenue::GetOpenOrders();
        }
        using trading::TradingVenue::GetOrder;
        types::Result<types::OrderStatus> GetOrder(
            const std::string& order_id) override {
            std::lock_guard lock(mu);
            return RecordingVenue::GetOrder(order_id);
        }
        types::Result<std::vector<types::Fill>> GetFills(
            types::Timestamp since) override {
            std::lock_guard lock(mu);
            return RecordingVenue::GetFills(since);
        }
    };

    auto v = std::make_shared<SyncedPushVenue>();
    v->pushes = true;
    v->pushes_live_on_subscribe = false;  // stream never confirms live=true
    venue = v;

    strategy->orders_on_start = 1;
    options.fill_poll_interval = std::chrono::milliseconds(10);
    options.fill_backstop_interval = std::chrono::seconds(30);
    options.holdings_check_interval = std::chrono::milliseconds(0);

    types::Fill missed = FillAtMinute("f-fast-poll", 1);
    missed.order_id = "order-1";
    v->fills = {missed};
    v->open_orders.clear();
    v->order_states["order-1"] =
        StatusOf("order-1", types::OrderState::kFilled, 1);

    std::promise<void> fill_done;
    std::promise<void> update_done;
    strategy->on_fill = [&] { fill_done.set_value(); };
    strategy->on_order_update = [&] { update_done.set_value(); };

    Start();
    EXPECT_EQ(fill_done.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    EXPECT_EQ(update_done.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    Finish();

    EXPECT_GE(v->get_fills_calls, 1);
    EXPECT_EQ(strategy->fills, std::vector<std::string>{"f-fast-poll"});
    ASSERT_EQ(strategy->updates.size(), 1u);
    EXPECT_EQ(std::get<0>(strategy->updates[0]), "order-1");
    EXPECT_EQ(std::get<1>(strategy->updates[0]), types::OrderState::kFilled);
}

TEST_F(RunnerTest,
       InitialLiveSignalCatchesUpOnStartFillAndSwitchesToBackstop) {
    // Part A: `live = true` arrives DURING OnStart() right after PlaceOrder,
    // before StartPoller() has even launched.
    {
        class LiveDuringOnStartStrategy : public strategy::Strategy {
           public:
            RecordingVenue* raw_venue = nullptr;
            std::vector<std::string> fills;
            std::vector<types::OrderState> states;
            std::promise<void> done;

            std::string_view Name() const override { return "onstart-live"; }
            Requirements Needs() const override {
                Requirements r;
                r.symbols = {kSymbol};
                r.bar_timeframes = {Timeframe::kH1};
                r.warmup_bars = 1;
                return r;
            }
            void OnStart(strategy::Context& ctx) override {
                types::OrderRequest req;
                req.symbol = kSymbol;
                req.side = types::Side::kBuy;
                req.type = types::OrderType::kLimit;
                req.limit_price = types::Decimal::FromInt(100);
                req.quantity = types::Decimal::FromInt(1);
                auto ack = ctx.Venue().PlaceOrder(req);
                ASSERT_OK(ack);

                // Order fills on the venue before the stream finishes
                // subscribing, then the stream reports `live = true` while
                // OnStart is still running.
                types::Fill f;
                f.fill_id = "f-onstart-window";
                f.order_id = ack->order_id;
                f.symbol = kSymbol;
                f.side = types::Side::kBuy;
                f.quantity = types::Decimal::FromInt(1);
                f.price = types::Decimal::FromInt(100);
                f.time = Hour(5) + std::chrono::minutes(1);
                raw_venue->fills = {f};
                raw_venue->open_orders.clear();
                types::OrderStatus closed;
                closed.order_id = ack->order_id;
                closed.symbol = kSymbol;
                closed.quantity = types::Decimal::FromInt(1);
                closed.filled_quantity = types::Decimal::FromInt(1);
                closed.state = types::OrderState::kFilled;
                raw_venue->order_states[ack->order_id] = closed;
                raw_venue->Push(trading::ExecutionUpdate{.live = true});
            }
            void OnFill(strategy::Context&, const types::Fill& f) override {
                fills.push_back(f.fill_id);
                CheckDone();
            }
            void OnOrderUpdate(strategy::Context&,
                               const types::OrderStatus& s) override {
                states.push_back(s.state);
                CheckDone();
            }
            void CheckDone() {
                if (!fills.empty() && !states.empty()) {
                    done.set_value();
                }
            }
        };

        auto v = std::make_shared<RecordingVenue>();
        v->pushes = true;
        v->pushes_live_on_subscribe = false;
        auto strat_owner = std::make_unique<LiveDuringOnStartStrategy>();
        auto* strat = strat_owner.get();
        strat->raw_venue = v.get();

        strategy::RunnerOptions opts = options;
        opts.fill_poll_interval = std::chrono::seconds(30);
        opts.fill_backstop_interval = std::chrono::seconds(30);
        opts.holdings_check_interval = std::chrono::milliseconds(0);

        auto r = std::make_unique<strategy::Runner>(
            data, v, std::move(strat_owner), opts, [] { return Hour(5); });
        std::thread loop([&] { EXPECT_TRUE(r->Run().has_value()); });
        EXPECT_EQ(strat->done.get_future().wait_for(std::chrono::seconds(5)),
                  std::future_status::ready);
        r->Stop();
        loop.join();

        EXPECT_EQ(v->get_fills_calls, 1);
        EXPECT_EQ(strat->fills, std::vector<std::string>{"f-onstart-window"});
        EXPECT_EQ(strat->states,
                  std::vector<types::OrderState>{types::OrderState::kFilled});
    }

    // Part B: `live = true` arrives after StartPoller() has parked.
    venue->pushes = true;
    venue->pushes_live_on_subscribe = false;
    strategy->orders_on_start = 1;
    options.fill_poll_interval = std::chrono::seconds(30);
    options.fill_backstop_interval = std::chrono::seconds(30);
    options.holdings_check_interval = std::chrono::milliseconds(0);

    std::promise<void> fill_done;
    std::promise<void> update_done;
    strategy->on_fill = [&] { fill_done.set_value(); };
    strategy->on_order_update = [&] { update_done.set_value(); };

    Start();
    types::Fill missed = FillAtMinute("f-before-first-live", 1);
    missed.order_id = "order-1";
    venue->fills = {missed};
    venue->open_orders.clear();
    venue->order_states["order-1"] =
        StatusOf("order-1", types::OrderState::kFilled, 1);
    venue->Push(trading::ExecutionUpdate{.live = true});

    EXPECT_EQ(fill_done.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    EXPECT_EQ(update_done.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    Finish();

    EXPECT_EQ(venue->get_fills_calls, 1);
    EXPECT_EQ(strategy->fills,
              std::vector<std::string>{"f-before-first-live"});
    ASSERT_EQ(strategy->updates.size(), 1u);
    EXPECT_EQ(std::get<1>(strategy->updates[0]), types::OrderState::kFilled);
}

TEST_F(RunnerTest,
       StreamDisconnectFallsBackToFastPollAndReconnectCatchesUpImmediately) {
    struct SyncedPushVenue : RecordingVenue {
        std::mutex mu;
        types::Result<std::vector<types::OrderStatus>> GetOpenOrders()
            override {
            std::lock_guard lock(mu);
            return RecordingVenue::GetOpenOrders();
        }
        using trading::TradingVenue::GetOrder;
        types::Result<types::OrderStatus> GetOrder(
            const std::string& order_id) override {
            std::lock_guard lock(mu);
            return RecordingVenue::GetOrder(order_id);
        }
        types::Result<std::vector<types::Fill>> GetFills(
            types::Timestamp since) override {
            std::lock_guard lock(mu);
            return RecordingVenue::GetFills(since);
        }
    };

    auto v = std::make_shared<SyncedPushVenue>();
    v->pushes = true;  // live=true synchronously on subscribe
    venue = v;

    strategy->orders_on_start = 3;  // order-1, order-2, order-3 tracked active
    options.fill_poll_interval = std::chrono::milliseconds(15);
    options.fill_backstop_interval = std::chrono::seconds(30);
    options.holdings_check_interval = std::chrono::milliseconds(0);

    std::promise<void> down_poll_1;
    std::promise<void> down_poll_2;
    std::promise<void> reconnect_fills;
    std::promise<void> reconnect_updates;
    std::promise<void> resubscribe_fill;
    strategy->on_fill = [&] {
        if (strategy->fills.size() == 1u) {
            down_poll_1.set_value();
        } else if (strategy->fills.size() == 2u) {
            down_poll_2.set_value();
        } else if (strategy->fills.size() == 4u) {
            reconnect_fills.set_value();
        } else if (strategy->fills.size() == 5u) {
            resubscribe_fill.set_value();
        }
    };
    strategy->on_order_update = [&] {
        if (strategy->updates.size() == 3u) {
            reconnect_updates.set_value();
        }
    };

    Start();
    EXPECT_EQ(v->get_fills_calls, 0);

    // Wait >= fill_poll_interval (15 ms) so `now >= last_poll + 15 ms` holds
    // when `live = false` arrives, triggering an immediate fallback poll.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    {
        std::lock_guard lock(v->mu);
        types::Fill f1 = FillAtMinute("f-down-1", 1);
        f1.order_id = "order-1";
        v->fills.push_back(f1);
        v->open_orders = {StatusOf("order-2", types::OrderState::kNew, 0),
                          StatusOf("order-3", types::OrderState::kNew, 0)};
        v->order_states["order-1"] =
            StatusOf("order-1", types::OrderState::kFilled, 1);
    }
    v->Push(trading::ExecutionUpdate{.live = false});
    ASSERT_EQ(down_poll_1.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);

    // While still down, periodic fill_poll_interval (15 ms) keeps polling.
    {
        std::lock_guard lock(v->mu);
        v->fills.push_back(FillAtMinute("f-down-2", 2));
    }
    ASSERT_EQ(down_poll_2.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);

    // Stream reconnects with a compound update carrying a live fill plus
    // `live = true`: both the pushed fill and the REST catch-up of f-missed and
    // order-2/order-3 arrive immediately, and polling returns to 30 s backstop.
    {
        std::lock_guard lock(v->mu);
        types::Fill missed = FillAtMinute("f-missed", 3);
        missed.order_id = "order-2";
        v->fills.push_back(missed);
        v->open_orders.clear();
        v->order_states["order-2"] =
            StatusOf("order-2", types::OrderState::kFilled, 1);
        v->order_states["order-3"] =
            StatusOf("order-3", types::OrderState::kCancelled, 0);
    }
    types::Fill live = FillAtMinute("f-live", 4);
    v->Push(trading::ExecutionUpdate{live, std::nullopt, true, false});

    ASSERT_EQ(reconnect_fills.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    ASSERT_EQ(reconnect_updates.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);

    // At most 1 latched catch-up pass can still be in flight if a 15 ms
    // down-poll landed right before `live = true`; across 4x
    // `fill_poll_interval` (60 ms), polling must not keep ticking at 15 ms.
    const int polls_after_reconnect = v->get_fills_calls.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    EXPECT_LE(v->get_fills_calls.load(), polls_after_reconnect + 1);

    // A subsequent `live = true` WITHOUT an intervening `live = false` (e.g. a
    // server-initiated resubscribe) still runs an immediate catch-up poll, and
    // then stays parked on the 30 s backstop with zero further polls.
    {
        std::lock_guard lock(v->mu);
        v->fills.push_back(FillAtMinute("f-resubscribe", 5));
    }
    v->Push(trading::ExecutionUpdate{.live = true});
    ASSERT_EQ(resubscribe_fill.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    const int polls_after_resubscribe = v->get_fills_calls.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(45));
    EXPECT_EQ(v->get_fills_calls.load(), polls_after_resubscribe);
    Finish();

    EXPECT_EQ(strategy->fills.size(), 5u);
    for (const char* id :
         {"f-down-1", "f-down-2", "f-missed", "f-live", "f-resubscribe"}) {
        EXPECT_NE(std::ranges::find(strategy->fills, id),
                  strategy->fills.end())
            << id;
    }
    ASSERT_EQ(strategy->updates.size(), 3u);
    EXPECT_EQ(std::get<0>(strategy->updates[0]), "order-1");
    EXPECT_EQ(std::get<1>(strategy->updates[0]), types::OrderState::kFilled);
    EXPECT_EQ(std::get<0>(strategy->updates[1]), "order-2");
    EXPECT_EQ(std::get<1>(strategy->updates[1]), types::OrderState::kFilled);
    EXPECT_EQ(std::get<0>(strategy->updates[2]), "order-3");
    EXPECT_EQ(std::get<1>(strategy->updates[2]), types::OrderState::kCancelled);
}

TEST_F(RunnerTest, VenueCatchUpIsPacedByFillPollInterval) {
    venue->pushes = true;  // live from the subscription: the backstop applies
    options.fill_poll_interval = std::chrono::milliseconds(300);
    options.fill_backstop_interval = std::chrono::seconds(30);
    options.holdings_check_interval = std::chrono::milliseconds(0);
    // When each poll started, stamped on the poller thread itself. Shared, so
    // a poll after an early ASSERT return finds it still alive.
    struct Polls {
        std::mutex mutex;
        std::vector<std::chrono::steady_clock::time_point> times;
    };
    auto polls = std::make_shared<Polls>();
    venue->before_get_fills = [polls] {
        std::lock_guard lock(polls->mutex);
        polls->times.push_back(std::chrono::steady_clock::now());
    };
    const auto poll_times = [polls] {
        std::lock_guard lock(polls->mutex);
        return polls->times;
    };
    const auto wait_for_polls = [&](std::size_t count) {
        for (int i = 0; i < 500 && poll_times().size() < count; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return poll_times().size() >= count;
    };

    Start();
    venue->Push(trading::ExecutionUpdate{.catch_up = true});
    ASSERT_TRUE(wait_for_polls(1));

    // A burst of catch-ups right after a poll makes one more poll, and not
    // until fill_poll_interval after the last one: a stream that keeps
    // dropping events polls no faster than the venue would be polled without
    // a stream.
    for (int i = 0; i < 5; ++i) {
        venue->Push(trading::ExecutionUpdate{.catch_up = true});
    }
    ASSERT_TRUE(wait_for_polls(2));
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    const auto times = poll_times();
    ASSERT_EQ(times.size(), 2u);
    EXPECT_GE(times[1] - times[0], std::chrono::milliseconds(300));
    Finish();
}

TEST_F(RunnerTest, VenueCatchUpDuringInFlightPollRunsOneFollowUpPass) {
    venue->pushes = true;
    strategy->orders_on_start = 1;  // order-1 tracked active
    options.fill_poll_interval = std::chrono::milliseconds(10);  // paces it
    options.fill_backstop_interval = std::chrono::seconds(30);
    options.holdings_check_interval = std::chrono::milliseconds(0);

    std::promise<void> poll1_in_flight;
    std::promise<void> release_poll1;
    std::shared_future<void> released = release_poll1.get_future().share();
    std::atomic<int> poll_pass{0};

    venue->open_orders = {StatusOf("order-1", types::OrderState::kNew, 0)};
    venue->before_get_fills = [&] {
        const int pass = ++poll_pass;
        if (pass == 1) {
            poll1_in_flight.set_value();
            released.wait();
        } else if (pass == 2) {
            // Mutated on the poller thread itself for the coalesced pass.
            types::Fill post_catch_up = FillAtMinute("f-after-catch-up", 1);
            venue->fills = {post_catch_up};
            venue->open_orders.clear();
            venue->order_states["order-1"] =
                StatusOf("order-1", types::OrderState::kExpired, 0);
        }
    };

    std::promise<void> caught_up;
    bool fill_ok = false;
    bool update_ok = false;
    const auto check_done = [&] {
        if (fill_ok && update_ok) {
            caught_up.set_value();
        }
    };
    strategy->on_fill = [&] {
        fill_ok = true;
        check_done();
    };
    strategy->on_order_update = [&] {
        update_ok = true;
        check_done();
    };

    Start();
    // Kick off Poll #1 via catch_up=true and pause it mid-flight in GetFills().
    venue->Push(trading::ExecutionUpdate{.catch_up = true});
    ASSERT_EQ(poll1_in_flight.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);

    // Two catch_up=true signals arrive while Poll #1 is mid-flight: they must
    // not be lost and must coalesce into a single Poll #2 pass.
    venue->Push(trading::ExecutionUpdate{.catch_up = true});
    venue->Push(trading::ExecutionUpdate{.catch_up = true});
    release_poll1.set_value();

    EXPECT_EQ(caught_up.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    Finish();

    EXPECT_EQ(poll_pass.load(), 2);
    EXPECT_EQ(strategy->fills,
              std::vector<std::string>{"f-after-catch-up"});
    ASSERT_EQ(strategy->updates.size(), 1u);
    EXPECT_EQ(std::get<0>(strategy->updates[0]), "order-1");
    EXPECT_EQ(std::get<1>(strategy->updates[0]), types::OrderState::kExpired);
}

TEST_F(RunnerTest,
       CatchUpWorksWhenIntervalsAreZeroAndPaperStartupDoesNotTriggerCatchUp) {
    auto ring = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(128);
    auto prev_logger = spdlog::default_logger();
    spdlog::set_default_logger(
        std::make_shared<spdlog::logger>("runner-paper-live", ring));
    struct RestoreLogger {
        std::shared_ptr<spdlog::logger> prev;
        ~RestoreLogger() { spdlog::set_default_logger(std::move(prev)); }
    } restore_logger{prev_logger};

    venue->pushes = true;
    venue->pushes_live_false_on_stop = true;  // Stop() emits live=false
    strategy->orders_on_start = 1;
    options.fill_poll_interval = std::chrono::milliseconds(0);
    options.fill_backstop_interval = std::chrono::milliseconds(0);
    options.holdings_check_interval = std::chrono::milliseconds(0);

    std::promise<void> fill_seen;
    std::promise<void> update_seen;
    strategy->on_fill = [&] { fill_seen.set_value(); };
    strategy->on_order_update = [&] { update_seen.set_value(); };

    Start();
    EXPECT_EQ(venue->get_fills_calls, 0);

    venue->fills = {FillAtMinute("f-zero-backstop", 1)};
    venue->open_orders.clear();
    venue->order_states["order-1"] =
        StatusOf("order-1", types::OrderState::kRejected, 0);
    venue->Push(trading::ExecutionUpdate{.catch_up = true});

    EXPECT_EQ(fill_seen.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    EXPECT_EQ(update_seen.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    Finish();

    EXPECT_EQ(venue->push_stops.load(), 1);
    EXPECT_EQ(venue->get_fills_calls, 1);
    EXPECT_EQ(strategy->fills, std::vector<std::string>{"f-zero-backstop"});
    ASSERT_EQ(strategy->updates.size(), 1u);
    EXPECT_EQ(std::get<1>(strategy->updates[0]), types::OrderState::kRejected);
    for (const std::string& line : ring->last_formatted()) {
        EXPECT_EQ(line.find("execution stream is down"), std::string::npos)
            << line;
    }

    // PaperTradingVenue emits `live = true` synchronously during
    // SubscribeExecutions(), so neither Drain() nor Run() logs a spurious
    // startup catch-up.
    trading::PaperOptions paper_opts;
    auto paper = std::make_shared<trading::PaperTradingVenue>(
        data, paper_opts, [] { return Hour(5); });
    auto strat_owner = std::make_unique<RecordingStrategy>();
    strat_owner->requirements.symbols = {kSymbol};
    strat_owner->requirements.bar_timeframes = {Timeframe::kH1};
    strat_owner->requirements.warmup_bars = 1;
    strategy::RunnerOptions paper_runner_opts = options;
    paper_runner_opts.fill_poll_interval = std::chrono::milliseconds(1);
    paper_runner_opts.fill_backstop_interval = std::chrono::seconds(30);
    auto paper_runner = std::make_unique<strategy::Runner>(
        data, paper, std::move(strat_owner), paper_runner_opts,
        [] { return Hour(5); });
    ASSERT_OK(paper_runner->Begin());
    EXPECT_TRUE(paper_runner->Drain());
    paper_runner->End();
    for (const std::string& line : ring->last_formatted()) {
        EXPECT_EQ(line.find("execution stream is live"), std::string::npos)
            << line;
        EXPECT_EQ(line.find("execution stream is down"), std::string::npos)
            << line;
    }
}

TEST_F(RunnerTest, AFillThatIsPushedAndPolledIsDeliveredOnce) {
    venue->pushes = true;
    Build();
    ASSERT_OK(runner->Begin());
    venue->fills = {FillAtMinute("f1", 1)};
    venue->Push(Pushed(FillAtMinute("f1", 1)));
    EXPECT_TRUE(runner->Drain());  // handles the push, then polls
    EXPECT_EQ(strategy->fills, std::vector<std::string>{"f1"});
    runner->End();
}

TEST_F(RunnerTest, TheBackstopPollFindsAnOlderFillThePushMissed) {
    venue->pushes = true;
    Build();
    ASSERT_OK(runner->Begin());
    venue->fills = {FillAt("before-the-run", 4), FillAtMinute("missed", 1),
                    FillAtMinute("pushed", 2)};
    venue->Push(Pushed(FillAtMinute("pushed", 2)));
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"pushed", "missed"}));
    runner->End();
}

TEST_F(RunnerTest, DropsAPushedFillOlderThanTheDuplicateCheckReaches) {
    venue->pushes = true;
    Build();
    ASSERT_OK(runner->Begin());
    venue->Push(Pushed(FillAtMinute("new", 30)));
    venue->Push(Pushed(FillAtMinute("stale", 19)));  // 11 minutes older
    venue->Push(Pushed(FillAtMinute("recent", 21)));
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"new", "recent"}));
    runner->End();
}

TEST_F(RunnerTest, PushedOrderChangesReachOnOrderUpdate) {
    venue->pushes = true;
    strategy->orders_on_start = 1;
    Build();
    ASSERT_OK(runner->Begin());
    types::OrderStatus status;
    status.order_id = "order-1";
    status.state = types::OrderState::kFilled;
    status.filled_quantity = types::Decimal::FromInt(1);
    types::Fill fill = FillAtMinute("f1", 1);
    fill.order_id = "order-1";
    venue->Push(trading::ExecutionUpdate{fill, status});
    venue->Push(trading::ExecutionUpdate{std::nullopt, status});  // again
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills, std::vector<std::string>{"f1"});
    ASSERT_EQ(strategy->updates.size(), 1u);
    EXPECT_EQ(std::get<1>(strategy->updates[0]), types::OrderState::kFilled);
    // The order is closed, so the poll does not ask about it.
    EXPECT_EQ(venue->get_order_calls, 0);
    runner->End();
}

TEST_F(RunnerTest, IgnoresAnOrderStateBehindTheOneAlreadySeen) {
    venue->pushes = true;
    strategy->orders_on_start = 1;  // "order-1", acknowledged as kNew
    Build();
    ASSERT_OK(runner->Begin());
    // Pushed: 2 filled. The poll then reads an older snapshot, 1 filled, as a
    // poll queued before the push would deliver it.
    venue->Push(trading::ExecutionUpdate{
        std::nullopt,
        StatusOf("order-1", types::OrderState::kPartiallyFilled, 2)});
    venue->open_orders = {
        StatusOf("order-1", types::OrderState::kPartiallyFilled, 1),
    };
    EXPECT_TRUE(runner->Drain());
    ASSERT_EQ(strategy->updates.size(), 1u);  // the push only
    EXPECT_EQ(std::get<2>(strategy->updates[0]), types::Decimal::FromInt(2));

    // A state that is ahead still gets through, and so does closing.
    venue->open_orders = {
        StatusOf("order-1", types::OrderState::kPartiallyFilled, 3),
    };
    EXPECT_TRUE(runner->Drain());
    venue->open_orders.clear();
    venue->order_states["order-1"] =
        StatusOf("order-1", types::OrderState::kCancelled, 3);
    EXPECT_TRUE(runner->Drain());
    ASSERT_EQ(strategy->updates.size(), 3u);
    EXPECT_EQ(std::get<2>(strategy->updates[1]), types::Decimal::FromInt(3));
    EXPECT_EQ(std::get<1>(strategy->updates[2]), types::OrderState::kCancelled);
    runner->End();
}

TEST_F(RunnerTest, PollsAsBeforeWhenTheVenueDoesNotPush) {
    venue->fills = {FillAtMinute("f1", 1)};
    options.fill_poll_interval = std::chrono::milliseconds(1);
    options.fill_backstop_interval = std::chrono::milliseconds(0);
    Start();
    for (int i = 0; i < 1000 && venue->get_fills_calls < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Finish();
    EXPECT_GE(venue->get_fills_calls, 2);
    EXPECT_EQ(strategy->fills, std::vector<std::string>{"f1"});
}

TEST_F(RunnerTest, HandlesQuotesWhileAPollIsInFlight) {
    strategy->requirements.quotes = true;
    std::promise<void> poll_started;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::atomic<bool> first{true};
    venue->before_get_fills = [&] {
        if (first.exchange(false)) {
            poll_started.set_value();
            released.wait();  // a slow venue: the poll hangs here
        }
    };
    std::promise<void> quote_seen;
    strategy->on_quote = [&] { quote_seen.set_value(); };
    options.fill_poll_interval = std::chrono::milliseconds(1);
    Start();
    poll_started.get_future().wait();

    types::Quote quote;
    quote.symbol = kSymbol;
    quote.bid = types::Decimal::FromInt(100);
    data->quote_callback(quote);
    const auto seen = quote_seen.get_future().wait_for(std::chrono::seconds(5));
    release.set_value();
    Finish();
    EXPECT_EQ(seen, std::future_status::ready);  // not held behind the poll
    EXPECT_EQ(strategy->quotes.size(), 1u);
}

TEST_F(RunnerTest, StopWaitsForAPollInFlight) {
    std::promise<void> poll_started;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::atomic<bool> first{true};
    venue->before_get_fills = [&] {
        if (first.exchange(false)) {
            poll_started.set_value();
            released.wait();
        }
    };
    options.fill_poll_interval = std::chrono::milliseconds(1);
    Build();
    auto started = strategy->started.get_future();
    auto done =
        std::async(std::launch::async, [this] { return runner->Run(); });
    started.wait();
    poll_started.get_future().wait();
    runner->Stop();
    // End() joins the poller before OnStop, so Run() cannot return yet.
    EXPECT_EQ(done.wait_for(std::chrono::milliseconds(50)),
              std::future_status::timeout);
    release.set_value();
    ASSERT_OK(done.get());
    EXPECT_TRUE(strategy->stopped);
}

TEST_F(RunnerTest, DrainProcessesEventsAndFillsOnTheCallingThread) {
    Build();
    ASSERT_OK(runner->Begin());
    data->Close(5);
    data->Close(6);
    venue->fills = {FillAt("f1", 6)};
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->bars,
              (std::vector<types::Timestamp>{Hour(5), Hour(6)}));
    EXPECT_EQ(strategy->fills, std::vector<std::string>{"f1"});

    EXPECT_TRUE(runner->Drain());  // nothing new
    EXPECT_EQ(strategy->fills.size(), 1u);

    runner->End();
    EXPECT_TRUE(strategy->stopped);
    EXPECT_EQ(data->stops.load(), 1);
}

TEST_F(RunnerTest, DrainCallsOnTimerOnceItIsDue) {
    strategy->requirements.timer_interval = std::chrono::seconds(1);
    auto now = std::make_shared<types::Timestamp>(Hour(5));
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options,
        [now] { return *now; });
    ASSERT_OK(runner->Begin());
    EXPECT_EQ(runner->NextTimer(), Hour(5) + std::chrono::seconds(1));
    *now += std::chrono::milliseconds(999);
    runner->Drain();
    EXPECT_TRUE(strategy->timers.empty());
    *now += std::chrono::milliseconds(1);
    runner->Drain();
    ASSERT_EQ(strategy->timers.size(), 1u);
    // A late tick is not made up: the next is an interval after it ran.
    *now += std::chrono::milliseconds(3500);
    runner->Drain();
    EXPECT_EQ(strategy->timers.size(), 2u);
    EXPECT_EQ(runner->NextTimer(), *now + std::chrono::seconds(1));
    runner->End();
}

TEST_F(RunnerTest, ATimerReArmsWhenTheClockStepsBack) {
    strategy->requirements.timer_interval = std::chrono::seconds(1);
    auto now = std::make_shared<types::Timestamp>(Hour(5));
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options,
        [now] { return *now; });
    ASSERT_OK(runner->Begin());
    // An hour back (NTP, a resumed VM): due a second from the new time, not
    // when the clock catches up.
    *now -= std::chrono::hours(1);
    runner->Drain();
    EXPECT_EQ(runner->NextTimer(), *now + std::chrono::seconds(1));
    *now += std::chrono::seconds(1);
    runner->Drain();
    EXPECT_EQ(strategy->timers.size(), 1u);
    runner->End();
}

TEST_F(RunnerTest, NoTimerUnlessAsked) {
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_FALSE(runner->NextTimer());
    runner->End();
}

// Run() wakes for the timer with nothing else arriving, by a clock that runs.
TEST_F(RunnerTest, RunWakesForTheTimer) {
    strategy->requirements.timer_interval = std::chrono::milliseconds(20);
    options.fill_poll_interval = std::chrono::milliseconds(0);
    std::promise<void> ticked;
    strategy->on_timer = [this, &ticked] {
        if (strategy->timers.size() == 3) {
            ticked.set_value();
        }
    };
    const auto started = std::chrono::steady_clock::now();
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options, [started] {
            return Hour(5) +
                   std::chrono::duration_cast<types::Timestamp::duration>(
                       std::chrono::steady_clock::now() - started);
        });
    thread = std::thread([this] { result = runner->Run(); });
    EXPECT_EQ(ticked.get_future().wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    Finish();
    ASSERT_GE(strategy->timers.size(), 3u);
    EXPECT_GE(strategy->timers[1] - strategy->timers[0],
              std::chrono::milliseconds(20));
}

TEST_F(RunnerTest, RecordsFillsAndAFinalPnlSnapshotWhenAskedTo) {
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = log;
    auto buy = FillAt("f1", 6);
    buy.quantity = types::Decimal::FromInt(2);
    buy.price = types::Decimal::FromInt(100);
    venue->fills = {buy};
    Build();
    ASSERT_OK(runner->Begin());
    data->Close(5);  // the mark: this bar closes at 5
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->fills == std::vector<std::string>{"f1"});
    runner->End();

    ASSERT_EQ(log->fills.size(), 1u);
    EXPECT_EQ(log->fills[0].fill_id, "f1");
    ASSERT_TRUE(log->finished.has_value());
    ASSERT_EQ(log->snapshots.size(), 1u);
    const auto& row = log->snapshots[0].second.at(0);
    EXPECT_EQ(row.symbol, kSymbol);
    EXPECT_EQ(row.quantity, types::Decimal::FromInt(2));
    EXPECT_EQ(row.average_price, types::Decimal::FromInt(100));
    EXPECT_EQ(row.mark_price, types::Decimal::FromInt(5));
    EXPECT_EQ(row.unrealized, types::Decimal::FromInt(-190));
}

TEST_F(RunnerTest, SnapshotsPnlWhileRunning) {
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = log;
    options.pnl_interval = std::chrono::milliseconds(1);
    options.fill_poll_interval = std::chrono::milliseconds(2);
    // A clock that moves, so the interval elapses.
    std::atomic<int> ticks{0};
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options,
        [&ticks] { return Hour(5) + std::chrono::milliseconds(10 * ticks++); });
    auto started = strategy->started.get_future();
    thread = std::thread([this] { result = runner->Run(); });
    started.wait();
    data->Close(5);
    for (int i = 0; i < 1000 && log->SnapshotCount() < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    Finish();
    EXPECT_GE(log->snapshots.size(), 2u);
}

// The account sync in the options reaches the recorder: it runs while the
// run goes on.
TEST_F(RunnerTest, SyncsTheAccountWhileRunning) {
    options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.fill_poll_interval = std::chrono::milliseconds(2);
    options.account_sync_interval = std::chrono::milliseconds(1);
    std::atomic<int> syncs{0};
    options.account_sync = [&]() -> types::Result<types::FillSync> {
        ++syncs;
        return types::FillSync{};
    };
    std::atomic<int> ticks{0};
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options,
        [&ticks] { return Hour(5) + std::chrono::milliseconds(10 * ticks++); });
    auto started = strategy->started.get_future();
    thread = std::thread([this] { result = runner->Run(); });
    started.wait();
    for (int i = 0; i < 1000 && syncs < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_GE(syncs, 2);
    Finish();
}

// With the clock standing still no sync falls due, so the one sync is the
// last, as the run ends.
TEST_F(RunnerTest, SyncsTheAccountOnceMoreAtTheEnd) {
    options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
    std::atomic<int> syncs{0};
    options.account_sync = [&]() -> types::Result<types::FillSync> {
        ++syncs;
        return types::FillSync{};
    };
    Start();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(syncs, 0);
    Finish();
    EXPECT_EQ(syncs, 1);
}

// Nothing else wakes the loop (no polling, no quotes, no timer): it still
// wakes for the sync.
TEST_F(RunnerTest, WakesForTheAccountSyncWhenNothingElseDoes) {
    options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.fill_poll_interval = std::chrono::milliseconds(0);
    options.account_sync_interval = std::chrono::milliseconds(50);
    std::atomic<int> syncs{0};
    options.account_sync = [&]() -> types::Result<types::FillSync> {
        ++syncs;
        return types::FillSync{};
    };
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options);  // the real clock
    auto started = strategy->started.get_future();
    thread = std::thread([this] { result = runner->Run(); });
    started.wait();
    for (int i = 0; i < 1000 && syncs < 1; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_GE(syncs, 1);
    Finish();
}

TEST_F(RunnerTest, RecordsNothingWithoutATradeLog) {
    venue->fills = {FillAt("f1", 6)};
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    runner->End();
    EXPECT_EQ(venue->get_fills_calls.load(), 2);  // Drain's polls only
}

TEST_F(RunnerTest, DrainReturnsFalseAfterStop) {
    Build();
    ASSERT_OK(runner->Begin());
    runner->Stop();
    EXPECT_FALSE(runner->Drain());
    runner->End();
}

TEST_F(RunnerTest, EndDoesNothingWhenBeginFailed) {
    data->fail_get_bars = true;
    Build();
    EXPECT_FALSE(runner->Begin());
    runner->End();
    EXPECT_FALSE(strategy->stopped);
}

// The same for OnFill: the fill after the one that threw is not delivered,
// and the run goes on.
TEST_F(RunnerTest, FaultsAStrategyWhoseFillHookThrows) {
    strategy->throw_on_fill = true;
    venue->fills = {FillAt("f1", 6), FillAt("f2", 7)};
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"f1"}));
    EXPECT_TRUE(runner->Drain());
    runner->End();
    EXPECT_FALSE(strategy->stopped);
}

TEST_F(RunnerTest, TradesThroughTheRiskGateWhenConfigured) {
    options.risk = trading::RiskLimits{};
    options.risk->allowed_symbols = {"ETH/USD"};
    Build();
    ASSERT_OK(runner->Begin());
    ASSERT_NE(runner->RiskGate(), nullptr);

    types::OrderRequest order;
    order.symbol = kSymbol;
    order.quantity = types::Decimal::FromInt(1);
    auto r = runner->RiskGate()->PlaceOrder(order);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().category, ErrorCategory::kRejected);
    EXPECT_EQ(venue->attempts, 0);
    runner->End();
}

TEST_F(RunnerTest, FeedsTheGatePricesFromBars) {
    options.risk = trading::RiskLimits{};
    options.risk->max_order_notional = types::Decimal::FromInt(100);
    Build();
    ASSERT_OK(runner->Begin());  // warmup leaves hour 4's close (4) as price
    auto gate = runner->RiskGate();

    types::OrderRequest order;
    order.symbol = kSymbol;
    order.quantity = types::Decimal::FromInt(20);  // 80 at price 4: allowed
    EXPECT_TRUE(gate->PlaceOrder(order));

    data->Close(5);
    ASSERT_TRUE(runner->Drain());  // price is now 5: 100, still allowed
    EXPECT_TRUE(gate->PlaceOrder(order));
    data->Close(6);
    ASSERT_TRUE(runner->Drain());  // price is now 6: 120 exceeds the limit
    EXPECT_FALSE(gate->PlaceOrder(order));
    runner->End();
}

// A bar strategy's gate gets quotes of its own: its limits would otherwise
// see a price only at each bar's close. The strategy does not see them.
TEST_F(RunnerTest, FeedsTheGateQuotesABarStrategyDidNotAskFor) {
    options.risk = trading::RiskLimits{};
    options.risk->max_order_notional = types::Decimal::FromInt(100);
    Build();
    ASSERT_OK(runner->Begin());  // warmup leaves hour 4's close (4) as price
    ASSERT_TRUE(data->quote_callback);
    auto gate = runner->RiskGate();

    types::OrderRequest order;
    order.symbol = kSymbol;
    order.quantity = types::Decimal::FromInt(20);  // 80 at price 4: allowed
    EXPECT_TRUE(gate->PlaceOrder(order));

    types::Quote quote;
    quote.symbol = kSymbol;
    quote.bid = types::Decimal::FromInt(5);
    quote.ask = types::Decimal::FromInt(7);
    data->quote_callback(quote);
    ASSERT_TRUE(runner->Drain());  // the mid is 6: 120 exceeds the limit
    EXPECT_FALSE(gate->PlaceOrder(order));
    EXPECT_TRUE(strategy->quotes.empty());
    runner->End();
}

// So are the marks of the recorded P&L.
TEST_F(RunnerTest, MarksTheRecordedPnlAtQuotesABarStrategyDidNotAskFor) {
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = log;
    auto buy = FillAt("f1", 6);
    buy.quantity = types::Decimal::FromInt(2);
    buy.price = types::Decimal::FromInt(100);
    venue->fills = {buy};
    Build();
    ASSERT_OK(runner->Begin());
    data->Close(5);  // a bar closes at 5, then a quote of 90 comes
    types::Quote quote;
    quote.symbol = kSymbol;
    quote.last = types::Decimal::FromInt(90);
    ASSERT_TRUE(data->quote_callback);
    data->quote_callback(quote);
    EXPECT_TRUE(runner->Drain());
    runner->End();

    ASSERT_EQ(log->snapshots.size(), 1u);
    const auto& row = log->snapshots[0].second.at(0);
    EXPECT_EQ(row.mark_price, types::Decimal::FromInt(90));
    EXPECT_EQ(row.unrealized, types::Decimal::FromInt(-20));
    EXPECT_TRUE(strategy->quotes.empty());
}

// Without those quotes a loss limit would lag by up to a bar: the run does
// not start.
TEST_F(RunnerTest, FailsWhenTheGatesQuotesCannotBeStreamed) {
    options.risk = trading::RiskLimits{};
    data->fail_stream_quotes = true;
    Build();
    auto begun = runner->Begin();
    ASSERT_FALSE(begun);
    EXPECT_EQ(begun.error().message, "quotes for the risk gate: no quotes");
    EXPECT_EQ(data->stops.load(), 1);  // the bar stream, closed again

    // A recorder alone is named as the reason.
    auto recorded = std::make_unique<RecordingStrategy>();
    recorded->requirements = strategy->requirements;
    strategy = recorded.get();
    strategy_owner = std::move(recorded);
    options.risk.reset();
    options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
    Build();
    begun = runner->Begin();
    ASSERT_FALSE(begun);
    EXPECT_EQ(begun.error().message, "quotes for the recorded P&L: no quotes");
    options.trade_log.reset();

    // A bar strategy with neither a gate nor a recorder asks for none.
    auto owner = std::make_unique<RecordingStrategy>();
    owner->requirements = strategy->requirements;
    strategy = owner.get();
    strategy_owner = std::move(owner);
    options.risk.reset();
    Build();
    ASSERT_OK(runner->Begin());
    runner->End();
}

// A paper venue is fed from the runner's own quote stream, so a paper run
// opens one quote stream rather than two, even for a bar strategy with no
// gate or recorder.
TEST_F(RunnerTest, FeedsThePaperVenueFromItsQuoteStream) {
    auto paper = std::make_shared<trading::PaperTradingVenue>(
        data, trading::PaperOptions{});
    auto owner = std::make_unique<RecordingStrategy>();
    owner->requirements = strategy->requirements;
    auto* bar_strategy = owner.get();
    strategy::Runner paper_runner(data, paper, std::move(owner), options,
                                  [] { return Hour(5); });
    ASSERT_OK(paper_runner.Begin());
    ASSERT_TRUE(data->quote_callback);

    types::Quote quote;
    quote.symbol = kSymbol;
    quote.bid = types::Decimal::FromInt(99);
    quote.ask = types::Decimal::FromInt(101);
    data->quote_callback(quote);

    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = types::Side::kBuy;
    buy.type = types::OrderType::kMarket;
    buy.quantity = types::Decimal::FromInt(1);
    auto ack = paper->PlaceOrder(buy);
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, types::OrderState::kFilled);
    EXPECT_TRUE(bar_strategy->quotes.empty());
    paper_runner.End();
}

TEST_F(RunnerTest, FailsWhenTheGateCannotReadPositions) {
    options.risk = trading::RiskLimits{};
    venue->fail_reads = true;
    Build();
    auto r = runner->Begin();
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().category, ErrorCategory::kNetwork);
    // The streams closed again: the bars, and the gate's quotes.
    EXPECT_EQ(data->stops.load(), 2);
}

TEST_F(RunnerTest, CancelsOrdersAlreadyOpenBeforeOnStart) {
    venue->cancel_all_result = {"left-1", "left-2"};
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_EQ(venue->cancel_all_calls, 1);
    EXPECT_FALSE(strategy->start_window.empty());  // OnStart ran
    runner->End();
}

types::OrderStatus OpenOrder(const char* id, types::Side side,
                             types::OrderType type, const char* quantity,
                             int created_hour = 0,
                             const char* symbol = kSymbol) {
    types::OrderStatus order;
    order.order_id = id;
    order.symbol = symbol;
    order.side = side;
    order.type = type;
    order.quantity = kestrel::testing::D(quantity);
    order.created_time = Hour(created_hour);
    return order;
}

types::Position PositionOf(const char* quantity) {
    types::Position position;
    position.symbol = kSymbol;
    position.quantity = kestrel::testing::D(quantity);
    return position;
}

using types::OrderType;
using types::Side;
using Ids = std::vector<std::string>;

// Long 1: the sell-stop protects it and stays; the buy-stop is an entry, and
// the target, a second full-size sell, would sell what the stop sells. Other
// symbols are not the strategy's.
TEST(EntriesToCancelTest, KeepsWhatClosesALongAndCancelsEntries) {
    const std::vector open = {
        OpenOrder("target", Side::kSell, OrderType::kLimit, "1", 0),
        OpenOrder("entry", Side::kBuy, OrderType::kStop, "1", 1),
        OpenOrder("stop", Side::kSell, OrderType::kStop, "1", 2),
        OpenOrder("other", Side::kBuy, OrderType::kLimit, "1", 0, "ETH/USD")};
    const auto cancel =
        strategy::EntriesToCancel(open, {kSymbol}, std::vector{PositionOf("1")},
                                  std::vector<types::Balance>{});
    EXPECT_EQ(cancel.ids, (Ids{"entry", "target"}));
}

TEST(EntriesToCancelTest, KeepsSellsThatFitAndCountsWhatIsLeftToFill) {
    auto partly = OpenOrder("partly", Side::kSell, OrderType::kLimit, "1", 0);
    partly.filled_quantity = kestrel::testing::D("0.6");
    const std::vector open = {
        partly, OpenOrder("half", Side::kSell, OrderType::kLimit, "0.5", 1),
        OpenOrder("late", Side::kSell, OrderType::kLimit, "0.2", 2)};
    // 0.4 left on the first and 0.5 fit within 1; 0.2 more does not.
    const auto cancel =
        strategy::EntriesToCancel(open, {kSymbol}, std::vector{PositionOf("1")},
                                  std::vector<types::Balance>{});
    EXPECT_EQ(cancel.ids, (Ids{"late"}));
}

// A spot venue reports no positions: the base asset held counts instead.
TEST(EntriesToCancelTest, UsesTheBaseAssetWithoutAPosition) {
    const std::vector open = {
        OpenOrder("stop", Side::kSell, OrderType::kStop, "0.5"),
        OpenOrder("entry", Side::kBuy, OrderType::kLimit, "0.5")};
    types::Balance btc;
    btc.asset = "BTC";
    btc.total = kestrel::testing::D("0.5");
    const auto cancel = strategy::EntriesToCancel(
        open, {kSymbol}, std::vector<types::Position>{}, std::vector{btc});
    EXPECT_EQ(cancel.ids, (Ids{"entry"}));
}

TEST(EntriesToCancelTest, CancelsEverythingWhenFlat) {
    const std::vector open = {
        OpenOrder("sell", Side::kSell, OrderType::kStop, "1"),
        OpenOrder("buy", Side::kBuy, OrderType::kStop, "1")};
    const auto cancel =
        strategy::EntriesToCancel(open, {kSymbol}, std::vector{PositionOf("0")},
                                  std::vector<types::Balance>{});
    EXPECT_EQ(cancel.ids, (Ids{"sell", "buy"}));
}

TEST(EntriesToCancelTest, KeepsTheBuyStopOfAShort) {
    const std::vector open = {
        OpenOrder("cover", Side::kBuy, OrderType::kStop, "1"),
        OpenOrder("more", Side::kSell, OrderType::kStop, "1")};
    const auto cancel = strategy::EntriesToCancel(
        open, {kSymbol}, std::vector{PositionOf("-1")},
        std::vector<types::Balance>{});
    EXPECT_EQ(cancel.ids, (Ids{"more"}));
}

// Holdings that could not be read: as on a spot account, sells close and
// buys open.
TEST(EntriesToCancelTest, WithoutHoldingsKeepsSellsAndCancelsBuys) {
    const std::vector open = {
        OpenOrder("sell", Side::kSell, OrderType::kStop, "5"),
        OpenOrder("buy", Side::kBuy, OrderType::kStop, "1")};
    const auto cancel =
        strategy::EntriesToCancel(open, {kSymbol}, std::nullopt, std::nullopt);
    EXPECT_EQ(cancel.ids, (Ids{"buy"}));
}

TEST_F(RunnerTest, CancelsEntriesButNotProtectiveStopsOnStop) {
    options.cancel_entries_on_stop = true;
    Build();
    ASSERT_OK(runner->Begin());
    venue->open_orders = {
        OpenOrder("stop", Side::kSell, OrderType::kStop, "1"),
        OpenOrder("entry", Side::kBuy, OrderType::kStop, "1")};
    venue->positions = {PositionOf("1")};
    runner->End();
    EXPECT_EQ(venue->cancels, (Ids{"entry"}));
    EXPECT_TRUE(strategy->stopped);
}

// An entry that fills as it is cancelled reaches OnFill before the strategy
// stops (where it would place its protective stop), even without a trade log.
TEST_F(RunnerTest, AnEntryThatFillsAsItIsCancelledStillReachesOnFill) {
    options.cancel_entries_on_stop = true;
    Build();
    ASSERT_OK(runner->Begin());
    venue->open_orders = {
        OpenOrder("entry", Side::kBuy, OrderType::kStop, "1")};
    venue->cancel_result = trading::CancelOutcome::kAlreadyFilled;
    venue->fills = {FillAt("f1", 6)};
    runner->End();
    EXPECT_EQ(venue->cancels, (Ids{"entry"}));
    EXPECT_EQ(strategy->fills, (Ids{"f1"}));
    EXPECT_TRUE(strategy->stopped);
}

TEST(EntriesToCancelTest, ReportsAHoldingLeftWithoutAClosingOrder) {
    const std::vector open = {
        OpenOrder("entry", Side::kBuy, OrderType::kStop, "1")};
    const auto cancel = strategy::EntriesToCancel(
        open, {kSymbol, kSymbol}, std::vector{PositionOf("1")},
        std::vector<types::Balance>{});
    EXPECT_EQ(cancel.ids, (Ids{"entry"}));  // once, though listed twice
    EXPECT_EQ(cancel.unprotected, std::vector<types::Symbol>{kSymbol});
}

TEST(EntriesToCancelTest, SharedBaseAssetBalanceIsNotCountedTwiceAcrossPairs) {
    const std::vector open = {
        OpenOrder("stop-usd", Side::kSell, OrderType::kStop, "2", 0, "ZEC/USD"),
        OpenOrder("stop-usdt", Side::kSell, OrderType::kStop, "2", 1,
                  "ZEC/USDT"),
    };
    types::Balance zec{
        "ZEC", kestrel::testing::D("2"), kestrel::testing::D("2"), {}};
    const auto cancel = strategy::EntriesToCancel(
        open, {"ZEC/USD", "ZEC/USDT"}, std::vector<types::Position>{},
        std::vector{zec});
    EXPECT_EQ(cancel.ids, (Ids{"stop-usdt"}));
    EXPECT_TRUE(cancel.unprotected.empty());

    // When only the second pair has the protective stop, neither pair is
    // reported unprotected.
    const std::vector second_only = {open[1]};
    const auto kept = strategy::EntriesToCancel(
        second_only, {"ZEC/USD", "ZEC/USDT"}, std::vector<types::Position>{},
        std::vector{zec});
    EXPECT_TRUE(kept.ids.empty());
    EXPECT_TRUE(kept.unprotected.empty());
}

TEST(EntriesToCancelTest, KeepsBothLegsOfAClosingOcoAndCountsItsQuantityOnce) {
    auto oco_limit = OpenOrder("oco-limit", Side::kSell, OrderType::kLimit, "1",
                               0);
    oco_limit.oco_id = "7000";
    auto oco_stop = OpenOrder("oco-stop", Side::kSell, OrderType::kStop, "1",
                              0);
    oco_stop.oco_id = "7000";
    const auto entry = OpenOrder("entry", Side::kBuy, OrderType::kStop, "1", 1);
    const auto extra_sell =
        OpenOrder("extra-sell", Side::kSell, OrderType::kLimit, "1", -1);

    // Long 1 under an OCO (limit + stop) plus a buy entry and an older
    // standalone sell limit: the OCO has a stop, sorts ahead of the standalone
    // limit, keeps both OCO legs for 1 unit total, and cancels the entry and
    // extra sell.
    const auto long_plan = strategy::EntriesToCancel(
        {oco_limit, entry, oco_stop, extra_sell}, {kSymbol},
        std::vector{PositionOf("1")}, std::vector<types::Balance>{});
    EXPECT_EQ(long_plan.ids, (Ids{"entry", "extra-sell"}));
    EXPECT_TRUE(long_plan.unprotected.empty());

    // Short 1 under a closing buy OCO: both buy legs stay, sell entry cancels.
    auto cover_limit =
        OpenOrder("cover-limit", Side::kBuy, OrderType::kLimit, "1", 0);
    cover_limit.oco_id = "8000";
    auto cover_stop =
        OpenOrder("cover-stop", Side::kBuy, OrderType::kStop, "1", 0);
    cover_stop.oco_id = "8000";
    const auto more_short =
        OpenOrder("more-short", Side::kSell, OrderType::kStop, "1", 1);
    const auto short_plan = strategy::EntriesToCancel(
        {cover_limit, cover_stop, more_short}, {kSymbol},
        std::vector{PositionOf("-1")}, std::vector<types::Balance>{});
    EXPECT_EQ(short_plan.ids, (Ids{"more-short"}));
    EXPECT_TRUE(short_plan.unprotected.empty());

    // Oversized OCO (2 > 1 held) and mixed-side OCO: both legs cancel and the
    // held share is reported unprotected.
    auto big_limit = oco_limit;
    auto big_stop = oco_stop;
    big_limit.quantity = kestrel::testing::D("2");
    big_stop.quantity = kestrel::testing::D("2");
    const auto big_plan = strategy::EntriesToCancel(
        {big_limit, big_stop}, {kSymbol}, std::vector{PositionOf("1")},
        std::vector<types::Balance>{});
    EXPECT_EQ(big_plan.ids, (Ids{"oco-limit", "oco-stop"}));
    EXPECT_EQ(big_plan.unprotected, std::vector<types::Symbol>{kSymbol});

    auto mixed_buy = oco_limit;
    mixed_buy.side = Side::kBuy;
    const auto mixed_plan = strategy::EntriesToCancel(
        {mixed_buy, oco_stop}, {kSymbol}, std::vector{PositionOf("1")},
        std::vector<types::Balance>{});
    EXPECT_EQ(mixed_plan.ids, (Ids{"oco-limit", "oco-stop"}));
    EXPECT_EQ(mixed_plan.unprotected, std::vector<types::Symbol>{kSymbol});

    // Shared spot base balance (2 ZEC): a 1-ZEC OCO on ZEC/USD consumes 1 ZEC
    // (not 2), leaving room for a 1-ZEC stop on ZEC/USDT.
    auto usd_lim =
        OpenOrder("usd-lim", Side::kSell, OrderType::kLimit, "1", 0, "ZEC/USD");
    auto usd_stp =
        OpenOrder("usd-stp", Side::kSell, OrderType::kStop, "1", 0, "ZEC/USD");
    usd_lim.oco_id = "9000";
    usd_stp.oco_id = "9000";
    const auto usdt_stp = OpenOrder("usdt-stp", Side::kSell, OrderType::kStop,
                                    "1", 1, "ZEC/USDT");
    types::Balance zec{
        "ZEC", kestrel::testing::D("2"), kestrel::testing::D("2"), {}};
    const auto spot_plan = strategy::EntriesToCancel(
        {usd_lim, usd_stp, usdt_stp}, {"ZEC/USD", "ZEC/USDT"},
        std::vector<types::Position>{}, std::vector{zec});
    EXPECT_TRUE(spot_plan.ids.empty());
    EXPECT_TRUE(spot_plan.unprotected.empty());
}

// End-to-end regression for the Dec 1 2026 live bug: on a venue where
// cancelling either OCO leg cancels both (PaperTradingVenue, Schwab,
// Binance.US), stopping the runner with a held position under a closing OCO
// leaves both OCO legs resting and cancels only open entries.
TEST_F(RunnerTest,
       StoppingWithHeldPositionUnderPaperOcoKeepsStopAndTargetOpen) {
    using kestrel::testing::D;
    trading::PaperOptions paper_opts;
    paper_opts.initial_balances["USD"] = D("50000");
    auto paper = std::make_shared<trading::PaperTradingVenue>(
        data, paper_opts, [] { return Hour(5); });
    ASSERT_OK(paper->Start({kSymbol}));

    types::Quote q;
    q.symbol = kSymbol;
    q.bid = D("100");
    q.ask = D("100.10");
    q.received_time = Hour(5);
    data->quote_callback(q);

    // Buy 1 BTC so the venue reports a 1-BTC long position, start the runner
    // with cancel_entries_on_stop, then rest a closing sell OCO (target 110,
    // stop 95) alongside a buy-limit entry (90).
    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = Side::kBuy;
    buy.type = OrderType::kMarket;
    buy.quantity = D("1");
    ASSERT_OK(paper->PlaceOrder(buy));

    options.cancel_entries_on_stop = true;
    runner = std::make_unique<strategy::Runner>(
        data, paper, std::move(strategy_owner), options,
        [] { return Hour(5); });
    ASSERT_OK(runner->Begin());

    types::OcoRequest oco;
    oco.symbol = kSymbol;
    oco.side = Side::kSell;
    oco.quantity = D("1");
    oco.limit_price = D("110");
    oco.stop_price = D("95");
    auto oco_ack = paper->PlaceOco(oco);
    ASSERT_OK(oco_ack);

    types::OrderRequest entry;
    entry.symbol = kSymbol;
    entry.side = Side::kBuy;
    entry.type = OrderType::kLimit;
    entry.quantity = D("1");
    entry.limit_price = D("90");
    auto entry_ack = paper->PlaceOrder(entry);
    ASSERT_OK(entry_ack);

    runner->End();
    EXPECT_EQ(paper->GetOrder(entry_ack->order_id)->state,
              types::OrderState::kCancelled);
    EXPECT_EQ(paper->GetOrder(oco_ack->stop.order_id)->state,
              types::OrderState::kNew);
    EXPECT_EQ(paper->GetOrder(oco_ack->limit.order_id)->state,
              types::OrderState::kNew);
    const auto open = paper->GetOpenOrders();
    ASSERT_OK(open);
    EXPECT_EQ(open->size(), 2u);
    paper->Stop();
}

TEST_F(RunnerTest,
       StartingFillsSeedTheRecorderNotTheGateAndDeduplicateBoundaryFills) {
    using kestrel::testing::D;
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = log;
    options.pnl_interval = std::chrono::milliseconds(0);
    options.risk = trading::RiskLimits{};
    options.risk->max_position_notional = D("250");
    options.risk->max_daily_loss = D("15");

    // Stored history up to Hour(5): a closed +40 round trip (must not leak
    // into realized P&L), plus 1 BTC @ 100 earlier and 1 BTC @ 100 right on
    // the Hour(5) startup boundary.
    types::Fill old_buy = FillAt("h-buy", 1);
    old_buy.side = Side::kBuy;
    old_buy.quantity = D("1");
    old_buy.price = D("60");
    types::Fill old_sell = FillAt("h-sell", 2);
    old_sell.side = Side::kSell;
    old_sell.quantity = D("1");
    old_sell.price = D("100");
    types::Fill open_buy = FillAt("h-open", 3);
    open_buy.side = Side::kBuy;
    open_buy.quantity = D("1");
    open_buy.price = D("100");
    types::Fill boundary = FillAt("h-boundary", 5);
    boundary.side = Side::kBuy;
    boundary.quantity = D("1");
    boundary.price = D("100");

    const std::vector<types::Fill> history = {
        old_buy,
        old_sell,
        open_buy,
        boundary,
    };
    options.starting_fills = [&](trading::TradingVenue&, const Clock& clock) {
        EXPECT_EQ(clock(), Hour(5));
        return types::Result<StartingFills>(StartingFills{clock(), history});
    };
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
    // `boundary` at Hour(5) also comes back from GetFills(Hour(5)); it must
    // not be delivered or counted a second time.
    venue->fills = {boundary};

    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->fills.empty());
    EXPECT_TRUE(log->fills.empty());

    auto gate = runner->RiskGate();
    ASSERT_NE(gate, nullptr);
    gate->NoteReferencePrice(kSymbol, D("100"));

    // The gate limits only what the strategy holds: the strategy adopts none
    // of the starting 2 BTC (AdoptedPositions), so they do not count against
    // max_position_notional (250), and +2 BTC @ 100 (200) is allowed, where
    // counting them would make it 400.
    types::OrderRequest buy_two;
    buy_two.symbol = kSymbol;
    buy_two.side = Side::kBuy;
    buy_two.type = OrderType::kLimit;
    buy_two.quantity = D("2");
    buy_two.limit_price = D("100");
    ASSERT_OK(gate->PlaceOrder(buy_two));

    // Selling 1 BTC of the starting 2 BTC at 80 realizes -20 for the
    // recorder against the 100 starting cost basis, but nothing for the
    // gate, so max_daily_loss (15) is not tripped and buys go on.
    types::Fill losing_sell = FillAt("in-run-sell", 5);
    losing_sell.time += std::chrono::seconds(1);
    losing_sell.side = Side::kSell;
    losing_sell.quantity = D("1");
    losing_sell.price = D("80");
    venue->fills.push_back(losing_sell);
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"in-run-sell"}));

    types::OrderRequest buy_small = buy_two;
    buy_small.quantity = D("0.1");
    ASSERT_OK(gate->PlaceOrder(buy_small));

    runner->End();
    ASSERT_EQ(log->snapshots.size(), 1u);
    const auto& row = log->snapshots[0].second.at(0);
    EXPECT_EQ(row.symbol, kSymbol);
    EXPECT_EQ(row.quantity, D("1"));
    EXPECT_EQ(row.average_price, D("100"));
    EXPECT_EQ(row.realized, D("-20"));
}

TEST_F(RunnerTest,
       StartingFillsStampSinceAfterSyncSoFillsDuringSyncAreNotDoubleCounted) {
    using kestrel::testing::D;
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = log;
    options.pnl_interval = std::chrono::milliseconds(0);
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = D("15");

    types::Timestamp now = Hour(5);
    const types::Timestamp mid_sync = Hour(5) + std::chrono::milliseconds(200);
    const types::Timestamp after_sync =
        Hour(5) + std::chrono::milliseconds(300);

    types::Fill open_buy = FillAt("h-open", 3);
    open_buy.side = Side::kBuy;
    open_buy.quantity = D("1");
    open_buy.price = D("80");

    // Lands while `starting_fills` is syncing (after Hour(5), before
    // `after_sync`), plus a fill right at `after_sync` that GetFills(since)
    // returns again on the first poll.
    types::Fill mid_fill = FillAt("mid-sync", 5);
    mid_fill.time = mid_sync;
    mid_fill.side = Side::kBuy;
    mid_fill.quantity = D("0.5");
    mid_fill.price = D("120");

    types::Fill end_sync_fill = FillAt("at-sync-end", 5);
    end_sync_fill.time = after_sync;
    end_sync_fill.side = Side::kBuy;
    end_sync_fill.quantity = D("0.5");
    end_sync_fill.price = D("120");

    venue->fills = {open_buy};
    venue->balances = {types::Balance{"BTC", D("1"), D("1"), {}}};
    options.starting_fills = [&](trading::TradingVenue&, const Clock& clock) {
        EXPECT_EQ(clock(), Hour(5));
        venue->fills.push_back(mid_fill);
        venue->fills.push_back(end_sync_fill);
        venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
        now = after_sync;
        return types::Result<StartingFills>(
            StartingFills{clock(), {open_buy, mid_fill, end_sync_fill}});
    };

    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options, [&] { return now; });
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());

    // Poll cursor started a lead before `after_sync` (not Hour(5)), and
    // neither sync-time fill was re-delivered or double-counted in the
    // recorder.
    EXPECT_EQ(venue->last_fills_since.load(),
              after_sync - strategy::Runner::kFillStartLead);
    EXPECT_TRUE(strategy->fills.empty());
    EXPECT_TRUE(log->fills.empty());

    runner->End();
    ASSERT_EQ(log->snapshots.size(), 1u);
    const auto& row = log->snapshots[0].second.at(0);
    EXPECT_EQ(row.quantity, D("2"));
    EXPECT_EQ(row.average_price, D("100"));  // (80 * 1 + 120 * 1) / 2
    EXPECT_EQ(row.realized, D("0"));
}

// Collects what is logged while it lives.
class LogCapture {
   public:
    LogCapture()
        : mSink(std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(256)) {
        spdlog::default_logger()->sinks().push_back(mSink);
    }
    ~LogCapture() {
        auto& sinks = spdlog::default_logger()->sinks();
        sinks.erase(std::remove(sinks.begin(), sinks.end(), mSink),
                    sinks.end());
    }
    bool Saw(const std::string& text) const {
        for (const auto& line : mSink->last_formatted()) {
            if (line.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
    bool SawAt(spdlog::level::level_enum level,
               const std::string& text) const {
        for (const auto& msg : mSink->last_raw()) {
            if (msg.level == level &&
                std::string_view(msg.payload.data(), msg.payload.size())
                        .find(text) != std::string_view::npos) {
                return true;
            }
        }
        return false;
    }

   private:
    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> mSink;
};

TEST_F(RunnerTest, ValuesUnexplainedStartingBalanceAtWarmupReferencePrice) {
    using kestrel::testing::D;
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    LogCapture captured;
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = log;
    options.pnl_interval = std::chrono::milliseconds(0);
    options.starting_fills = [](trading::TradingVenue&, const Clock& clock) {
        return types::Result<StartingFills>(StartingFills{clock(), {}});
    };
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};

    Build();  // warmup loads BarAt(2..4), so newest close is 4
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(captured.Saw("BTC/USD"));

    // Selling at the startup reference price (4) realizes zero phantom P&L.
    types::Fill sell = FillAt("s1", 6);
    sell.side = Side::kSell;
    sell.quantity = D("1");
    sell.price = D("4");
    venue->fills = {sell};
    EXPECT_TRUE(runner->Drain());
    runner->End();

    ASSERT_EQ(log->snapshots.size(), 1u);
    const auto& row = log->snapshots[0].second.at(0);
    EXPECT_EQ(row.quantity, D("1"));
    EXPECT_EQ(row.average_price, D("4"));
    EXPECT_EQ(row.realized, D("0"));
}

// A strategy that adopts the account's coins at its start (adopt_holdings)
// reports them as held after OnStart: the gate counts them, at their cost from
// the fill history the recorder replays.
TEST_F(RunnerTest, TheGateCountsWhatTheStrategyAdoptsAtItsFillHistoryCost) {
    using kestrel::testing::D;
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = log;
    options.pnl_interval = std::chrono::milliseconds(0);
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = D("15");
    types::Fill bought = FillAt("h-buy", 3);
    bought.side = types::Side::kBuy;
    bought.quantity = D("2");
    bought.price = D("100");
    options.starting_fills = [&](trading::TradingVenue&, const Clock& clock) {
        return types::Result<StartingFills>(StartingFills{clock(), {bought}});
    };
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("2")}};

    Build();
    ASSERT_OK(runner->Begin());
    auto gate = runner->RiskGate();
    ASSERT_NE(gate, nullptr);
    gate->NoteReferencePrice(kSymbol, D("100"));

    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = types::Side::kBuy;
    buy.type = types::OrderType::kLimit;
    buy.quantity = D("0.1");
    buy.limit_price = D("100");
    ASSERT_OK(gate->PlaceOrder(buy));  // taking them over lost nothing

    // Selling 1 at 80 realizes -20 against the history's cost of 100, over
    // max_daily_loss (15); counted against the startup price (4) it would
    // be a gain.
    types::Fill sell = FillAt("in-run-sell", 5);
    sell.time += std::chrono::seconds(1);
    sell.side = types::Side::kSell;
    sell.quantity = D("1");
    sell.price = D("80");
    venue->fills.push_back(sell);
    EXPECT_TRUE(runner->Drain());
    auto refused = gate->PlaceOrder(buy);
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().message.find("daily loss limit reached"),
              std::string::npos)
        << refused.error().message;

    // The one left can still be sold, not more.
    types::OrderRequest sell_rest = buy;
    sell_rest.side = types::Side::kSell;
    sell_rest.quantity = D("1.1");
    EXPECT_FALSE(gate->PlaceOrder(sell_rest));
    sell_rest.quantity = D("1");
    ASSERT_OK(gate->PlaceOrder(sell_rest));
    runner->End();
}

TEST_F(RunnerTest, AnAdoptedHoldingCanBeSoldWhileTheGateIsHalted) {
    using kestrel::testing::D;
    options.risk = trading::RiskLimits{};
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("2")}};
    Build();
    ASSERT_OK(runner->Begin());
    auto gate = runner->RiskGate();
    ASSERT_OK(gate->Halt("test"));

    types::OrderRequest sell;
    sell.symbol = kSymbol;
    sell.side = types::Side::kSell;
    sell.type = types::OrderType::kLimit;
    sell.quantity = D("2.5");
    sell.limit_price = D("4");
    EXPECT_FALSE(gate->PlaceOrder(sell));  // more than was adopted
    sell.quantity = D("2");
    ASSERT_OK(gate->PlaceOrder(sell));
    runner->End();
}

// Without [recording] (or on a venue with no fill history) the gate counts
// them at the startup price, and says so.
TEST_F(RunnerTest, WithoutFillHistoryAnAdoptedHoldingIsCountedAtTheStartPrice) {
    using kestrel::testing::D;
    LogCapture captured;
    options.risk = trading::RiskLimits{};
    options.risk->max_loss_per_position = D("1.5");
    options.risk->watch_interval = std::chrono::milliseconds(0);
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("2")}};

    Build();  // warmup loads BarAt(2..4), so the newest close is 4
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(captured.Saw("startup price"));
    auto gate = runner->RiskGate();
    gate->NoteReferencePrice(kSymbol, D("3.5"));  // -1 on 2 at 4
    EXPECT_TRUE(venue->orders.empty());

    gate->NoteReferencePrice(kSymbol, D("3.25"));  // -1.5: closed at market
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, types::Side::kSell);
    EXPECT_EQ(venue->orders[0].type, types::OrderType::kMarket);
    EXPECT_EQ(venue->orders[0].quantity, D("2"));
    runner->End();
}

// Replayed account_fills with no fills for the symbol (a transfer in, buys
// before the first sync, or [recording] without [database]) still fell back to
// the startup price: the gate warns rather than claiming fill-history cost.
TEST_F(RunnerTest,
       EmptyReplayedHistoryWarnsThatAdoptedHoldingsUseStartupPrice) {
    using kestrel::testing::D;
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    LogCapture captured;
    options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.pnl_interval = std::chrono::milliseconds(0);
    options.risk = trading::RiskLimits{};
    options.risk->max_loss_per_position = D("1.5");
    options.risk->watch_interval = std::chrono::milliseconds(0);
    options.starting_fills = [](trading::TradingVenue&, const Clock& clock) {
        return types::Result<StartingFills>(StartingFills{clock(), {}});
    };
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("2")}};

    Build();  // warmup close is 4
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(captured.SawAt(spdlog::level::warn,
                               "counting them at the startup price, 4"));
    EXPECT_TRUE(captured.SawAt(
        spdlog::level::warn, "loss on them before this start is not counted"));
    EXPECT_FALSE(captured.Saw("at their cost from the fill history"));

    runner->RiskGate()->NoteReferencePrice(kSymbol, D("3.25"));  // -1.5 on 2@4
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, types::Side::kSell);
    EXPECT_EQ(venue->orders[0].quantity, D("2"));
    runner->End();
}

// When account_fills explains only part of the wallet balance, the unexplained
// coins are blended at the startup price: the gate counts the blended cost and
// warns that a loss before this start on the unexplained part is not counted.
TEST_F(RunnerTest,
       PartiallyExplainedHistoryWarnsOnBlendedStartupPriceForAdoptedHoldings) {
    using kestrel::testing::D;
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    LogCapture captured;
    options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.pnl_interval = std::chrono::milliseconds(0);
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = D("15");
    types::Fill bought = FillAt("h-buy", 3);
    bought.side = types::Side::kBuy;
    bought.quantity = D("1");
    bought.price = D("100");
    options.starting_fills = [&](trading::TradingVenue&, const Clock& clock) {
        return types::Result<StartingFills>(StartingFills{clock(), {bought}});
    };
    // 1 BTC @ 100 from history + 1 BTC unexplained @ startup price 4 -> 2 @ 52.
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("2")}};

    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(captured.SawAt(spdlog::level::warn,
                               "fill history explains only 1 of 2 BTC/USD"));
    EXPECT_TRUE(captured.SawAt(spdlog::level::warn, "blended cost, 52"));
    EXPECT_TRUE(captured.SawAt(
        spdlog::level::warn,
        "loss before this start on the unexplained part is not counted"));
    EXPECT_FALSE(captured.Saw("at their cost from the fill history"));

    auto gate = runner->RiskGate();
    gate->NoteReferencePrice(kSymbol, D("52"));
    types::Fill sell = FillAt("in-run-sell", 5);
    sell.time += std::chrono::seconds(1);
    sell.side = types::Side::kSell;
    sell.quantity = D("1");
    sell.price = D("32");  // -20 against blended 52 -> over max_daily_loss (15)
    venue->fills.push_back(sell);
    EXPECT_TRUE(runner->Drain());

    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = types::Side::kBuy;
    buy.type = types::OrderType::kLimit;
    buy.quantity = D("0.1");
    buy.limit_price = D("32");
    EXPECT_FALSE(gate->PlaceOrder(buy));
    runner->End();
}

// PrepareAdoption does not re-call StartupReferencePrice for a symbol that
// ReconcileStartingPositions already tried and found unpriceable.
TEST_F(RunnerTest, UnpriceableAdoptedHoldingLooksUpStartupPriceOnce) {
    using kestrel::testing::D;
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    LogCapture captured;
    data->history.clear();
    strategy->requirements.warmup_bars = 0;
    options.risk = trading::RiskLimits{};
    options.starting_fills = [](trading::TradingVenue&, const Clock& clock) {
        return types::Result<StartingFills>(StartingFills{clock(), {}});
    };
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("2")}};

    Build();
    ASSERT_OK(runner->Begin());
    // StartupReferencePrice queries 1m then 1h once in LoadStartingBasis (2
    // GetBars calls total, not 4).
    EXPECT_EQ(data->get_bars_calls.size(), 2u);
    EXPECT_TRUE(
        captured.SawAt(spdlog::level::warn, "no fill history and no price"));
    runner->End();
}

// A venue that reports positions (Schwab, the paper venue) counts them
// itself: the gate adopts only what the strategy holds beyond them.
TEST_F(RunnerTest, TheGateAdoptsOnlyWhatTheVenuesPositionsDoNotCover) {
    using kestrel::testing::D;
    options.risk = trading::RiskLimits{};
    venue->positions = {types::Position{kSymbol, D("1"), D("100"), D("0")}};
    venue->balances = {types::Balance{"BTC", D("1.5"), D("1.5"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("1.5")}};
    Build();
    ASSERT_OK(runner->Begin());
    auto gate = runner->RiskGate();
    ASSERT_OK(gate->Halt("test"));

    // 1 the venue's and 0.5 beyond it: 1.5 held, not 2.5.
    types::OrderRequest sell;
    sell.symbol = kSymbol;
    sell.side = types::Side::kSell;
    sell.type = types::OrderType::kLimit;
    sell.quantity = D("1.6");
    sell.limit_price = D("4");
    EXPECT_FALSE(gate->PlaceOrder(sell));
    sell.quantity = D("1.5");
    ASSERT_OK(gate->PlaceOrder(sell));
    runner->End();
}

// The adoption comes before the strategy's first order, so none of the run's
// fills is counted before it: here a halted gate lets OnStart sell what the
// strategy took over.
TEST_F(RunnerTest, TheGateCountsAnAdoptedHoldingBeforeTheFirstOrder) {
    using kestrel::testing::D;
    options.risk = trading::RiskLimits{};
    venue->balances = {types::Balance{"BTC", D("1"), D("1"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("1")}};
    strategy->orders_on_start = 1;
    strategy->start_side = types::Side::kSell;
    Build();
    ASSERT_OK(runner->RiskGate()->Halt("before the start"));
    ASSERT_OK(runner->Begin());
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, types::Side::kSell);
    runner->End();
}

// A venue whose clock is behind ours can stamp a fill of an order placed
// just after the start before it: the first poll and the gate's loss count
// reach back Runner::kFillStartLead for it.
TEST_F(RunnerTest, AFillOfTheRunsOrderStampedBeforeTheStartIsDeliveredOnce) {
    using kestrel::testing::D;
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = D("15");
    strategy->orders_on_start = 1;  // order-1
    types::Fill early = FillAt("early", 5);
    early.time -= std::chrono::seconds(5);
    early.order_id = "order-1";
    early.side = types::Side::kBuy;
    early.price = D("10");
    early.fee = D("10");
    early.fee_asset = "USD";

    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(venue->last_fills_since.load(),
              Hour(5) - strategy::Runner::kFillStartLead);
    venue->fills = {early};  // shows up once the order is out
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"early"}));
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"early"}));

    auto gate = runner->RiskGate();
    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = types::Side::kBuy;
    buy.type = types::OrderType::kLimit;
    buy.quantity = D("1");
    buy.limit_price = D("10");
    ASSERT_OK(gate->PlaceOrder(buy));  // lost its fee, 10, of 15
    ASSERT_OK(gate->PlaceOrder(buy));  // counted once, not 20

    types::Fill later = FillAt("later", 5);
    later.order_id = "order-1";
    later.side = types::Side::kBuy;
    later.price = D("10");
    later.fee = D("5");
    later.fee_asset = "USD";
    venue->fills.push_back(later);
    EXPECT_FALSE(gate->PlaceOrder(buy));  // 15: the early fee counted
    runner->End();
}

// In the lead, a fill of an order the run did not place (an earlier run's,
// a manual one) is not the run's, even on a venue that does not share its
// fills and so reports every fill as the run's.
TEST_F(RunnerTest, AnotherOrdersFillStampedBeforeTheStartIsNotTheRuns) {
    using kestrel::testing::D;
    LogCapture captured;
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = D("10");
    types::Fill earlier = FillAt("earlier", 5);
    earlier.time -= std::chrono::seconds(5);
    earlier.order_id = "earlier-run-order";
    earlier.side = types::Side::kBuy;
    earlier.fee = D("10");
    earlier.fee_asset = "USD";
    types::Fill manual = earlier;
    manual.fill_id = "manual";
    manual.order_id.clear();
    manual.time = Hour(5) - std::chrono::seconds(1);
    venue->fills = {earlier, manual};

    types::Timestamp now = Hour(5);
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options, [&] { return now; });
    ASSERT_OK(runner->Begin());
    // Within the lead after the start, they wait: their order may be the
    // run's and not known yet.
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->fills.empty());
    EXPECT_FALSE(captured.Saw("stamped before the start"));

    auto gate = runner->RiskGate();
    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = types::Side::kBuy;
    buy.type = types::OrderType::kLimit;
    buy.quantity = D("1");
    buy.limit_price = D("10");
    ASSERT_OK(gate->PlaceOrder(buy));  // neither fee counted

    // Then they are dropped, said once, and never counted.
    now += strategy::Runner::kFillStartLead;
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->fills.empty());
    EXPECT_TRUE(captured.Saw("stamped before the start"));
    ASSERT_OK(gate->PlaceOrder(buy));
    runner->End();
}

// An order the strategy takes over in OnStart (Context::TrackOrder) that the
// run did not place: its fill stamped before the start is in the starting
// balances already, so it is neither delivered nor counted.
TEST_F(RunnerTest, AnAdoptedOrdersFillStampedBeforeTheStartIsNotCounted) {
    using kestrel::testing::D;
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = D("10");
    types::OrderStatus old_order;
    old_order.order_id = "adopted-1";
    old_order.symbol = kSymbol;
    old_order.side = types::Side::kBuy;
    old_order.type = types::OrderType::kLimit;
    old_order.quantity = D("2");
    old_order.limit_price = D("10");
    old_order.filled_quantity = D("1");
    old_order.state = types::OrderState::kPartiallyFilled;
    strategy->track_on_start = old_order;
    types::Fill early = FillAt("adopted-early", 5);
    early.time -= std::chrono::seconds(5);
    early.order_id = "adopted-1";
    early.side = types::Side::kBuy;
    early.price = D("10");
    early.fee = D("10");
    early.fee_asset = "USD";
    venue->fills = {early};

    LogCapture captured;
    types::Timestamp now = Hour(5);
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options, [&] { return now; });
    ASSERT_OK(runner->Begin());
    // Known but adopted, its order never becomes the run's: dropped at once,
    // not held back for the lead.
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->fills.empty());
    EXPECT_TRUE(captured.Saw("stamped before the start"));
    now += strategy::Runner::kFillStartLead;

    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = types::Side::kBuy;
    buy.type = types::OrderType::kLimit;
    buy.quantity = D("1");
    buy.limit_price = D("10");
    ASSERT_OK(runner->RiskGate()->PlaceOrder(buy));  // its fee not counted

    // A fill of it after the start is the run's as usual.
    types::Fill later = early;
    later.fill_id = "adopted-later";
    later.time = now;
    venue->fills.push_back(later);
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"adopted-later"}));
    runner->End();
}

// An unanswered placement (#58) on a venue that does not share its fills:
// its fill, stamped before the start, can come before the order is found and
// claimed. It waits for the claim, then is delivered and counted.
TEST_F(RunnerTest, AnUnansweredOrdersFillBeforeTheStartWaitsForItsClaim) {
    using kestrel::testing::D;
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = D("10");
    strategy->orders_on_start = 1;
    venue->reject_category = ErrorCategory::kTimeout;
    Build();
    ASSERT_OK(runner->Begin());
    venue->reject_category.reset();

    types::Fill early = FillAt("unanswered-early", 5);
    early.time -= std::chrono::seconds(5);
    early.order_id = "late-1";
    early.side = types::Side::kBuy;
    early.price = D("10");
    early.fee = D("10");
    early.fee_asset = "USD";
    venue->fills = {early};
    EXPECT_TRUE(runner->Drain());  // the order is not found yet
    EXPECT_TRUE(strategy->fills.empty());

    types::OrderStatus found;
    found.order_id = "late-1";
    found.symbol = kSymbol;
    found.side = types::Side::kBuy;
    found.type = types::OrderType::kLimit;
    found.quantity = D("1");
    found.limit_price = D("10");
    found.state = types::OrderState::kNew;
    found.created_time = Hour(5);
    venue->open_orders = {found};
    venue->order_states["late-1"] = found;
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"unanswered-early"}));

    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = types::Side::kBuy;
    buy.type = types::OrderType::kLimit;
    buy.quantity = D("1");
    buy.limit_price = D("10");
    auto refused = runner->RiskGate()->PlaceOrder(buy);
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().message.find("daily loss limit reached"),
              std::string::npos)
        << refused.error().message;
    runner->End();
}

// The adoption also comes before an OCO placed first in OnStart.
TEST_F(RunnerTest, TheGateCountsAnAdoptedHoldingBeforeTheFirstOco) {
    using kestrel::testing::D;
    options.risk = trading::RiskLimits{};
    venue->oco = true;
    venue->balances = {types::Balance{"BTC", D("1"), D("1"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("1")}};
    strategy->oco_on_start = true;
    strategy->start_side = types::Side::kSell;
    Build();
    ASSERT_OK(runner->RiskGate()->Halt("before the start"));
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(strategy->oco_placed);
    EXPECT_EQ(venue->ocos.size(), 1u);
    runner->End();
}

// A fill stamped before the start whose ownership cannot be checked (GetOrder
// keeps failing) is held back only until the lead has passed after the
// start; then it is dropped, said once, and no longer looked up.
TEST_F(RunnerTest, AnUncheckableFillBeforeTheStartIsDroppedAfterTheLead) {
    using kestrel::testing::D;
    LogCapture captured;
    venue->shared_account_fills = true;
    venue->client_id_prefix = "kst-2-abcd-";
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = D("10");
    types::Fill early = FillAt("uncheckable", 5);
    early.time -= std::chrono::seconds(5);
    early.order_id = "x";
    early.side = types::Side::kBuy;
    early.fee = D("10");
    early.fee_asset = "USD";
    venue->fills = {early};
    venue->per_order_errors["x"] = ErrorCategory::kRateLimit;

    types::Timestamp now = Hour(5);
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options, [&] { return now; });
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->fills.empty());
    EXPECT_FALSE(captured.Saw("stamped before the start"));

    now += strategy::Runner::kFillStartLead;
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(captured.Saw("stamped before the start"));
    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = types::Side::kBuy;
    buy.type = types::OrderType::kLimit;
    buy.quantity = D("1");
    buy.limit_price = D("10");
    ASSERT_OK(runner->RiskGate()->PlaceOrder(buy));  // dropped by the gate too
    const int lookups = venue->get_order_calls;
    EXPECT_TRUE(runner->Drain());
    ASSERT_OK(runner->RiskGate()->PlaceOrder(buy));
    EXPECT_EQ(venue->get_order_calls, lookups);  // no longer looked up
    EXPECT_TRUE(strategy->fills.empty());
    runner->End();
}

// On a live execution stream (mPushed && mStreamLive), a pushed pre-start fill
// held back by HandleExecution wakes mPollerWake and bounds the poller's wait
// by mRunStart + kFillStartLead even when fill_backstop_interval is 0 or 30 s.
TEST_F(RunnerTest,
       PushedPreStartFillOnLiveStreamWakesPollerAndBoundsDueByTheLead) {
    using kestrel::testing::D;
    for (const auto backstop :
         {std::chrono::milliseconds(0),
          std::chrono::milliseconds(std::chrono::seconds(30))}) {
        SCOPED_TRACE(backstop.count());
        LogCapture captured;
        auto local_data = std::make_shared<FakeDataSource>();
        for (int h = 0; h <= 10; ++h) {
            local_data->history.push_back(BarAt(h));
        }
        auto local_venue = std::make_shared<RecordingVenue>();
        local_venue->pushes = true;
        local_venue->pushes_live_on_subscribe = true;

        types::Fill early = FillAt("pushed-pre-start", 5);
        early.time -= std::chrono::seconds(5);
        early.order_id = "unknown-order";
        early.side = types::Side::kBuy;
        local_venue->fills = {early};

        auto strat_owner = std::make_unique<RecordingStrategy>();
        auto* strat = strat_owner.get();
        strat->requirements.symbols = {kSymbol};
        strat->requirements.bar_timeframes = {Timeframe::kH1};
        strat->requirements.warmup_bars = 3;

        strategy::RunnerOptions opts;
        opts.fill_backstop_interval = backstop;
        opts.fill_poll_interval = std::chrono::seconds(30);

        std::atomic<std::int64_t> t0_ns{0};
        const types::Timestamp base_near_lead =
            Hour(5) + strategy::Runner::kFillStartLead -
            std::chrono::milliseconds(40);
        auto local_runner = std::make_unique<strategy::Runner>(
            local_data, local_venue, std::move(strat_owner), opts,
            [&]() -> types::Timestamp {
                const std::int64_t anchor = t0_ns.load();
                if (anchor == 0) {
                    return Hour(5);
                }
                const auto elapsed =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch() -
                        std::chrono::nanoseconds(anchor));
                return base_near_lead + elapsed;
            });

        auto started = strat->started.get_future();
        std::thread run_thread([&] { result = local_runner->Run(); });
        started.wait();

        // Only 40 ms remain in kFillStartLead, while both poll intervals are
        // off or 30 s: only the lead bound on mPollerWake drops the fill soon.
        t0_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
        local_venue->pushed(trading::ExecutionUpdate{.fill = early});

        bool dropped = false;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            if (captured.Saw("stamped before the start")) {
                dropped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        EXPECT_TRUE(dropped);

        local_runner->Stop();
        run_thread.join();
        ASSERT_OK(result);
        EXPECT_TRUE(strat->fills.empty());
    }

    // With fill_backstop_interval == 0, a pushed pre-start fill of an
    // unanswered placement also wakes the poller so FetchOrders claims the
    // order and DeliverPolled delivers the fill promptly.
    {
        auto local_data = std::make_shared<FakeDataSource>();
        for (int h = 0; h <= 10; ++h) {
            local_data->history.push_back(BarAt(h));
        }
        auto local_venue = std::make_shared<RecordingVenue>();
        local_venue->pushes = true;
        local_venue->pushes_live_on_subscribe = true;
        local_venue->reject_category = ErrorCategory::kTimeout;

        types::Fill early = FillAt("pushed-unanswered", 5);
        early.time -= std::chrono::seconds(5);
        early.order_id = "late-1";
        early.side = types::Side::kBuy;
        early.price = D("10");
        local_venue->fills = {early};

        types::OrderStatus found;
        found.order_id = "late-1";
        found.symbol = kSymbol;
        found.side = types::Side::kBuy;
        found.type = types::OrderType::kLimit;
        found.quantity = D("1");
        found.limit_price = D("10");
        found.state = types::OrderState::kNew;
        found.created_time = Hour(5);

        std::promise<void> filled;
        auto filled_future = filled.get_future();
        auto strat_owner = std::make_unique<RecordingStrategy>();
        auto* strat = strat_owner.get();
        strat->requirements.symbols = {kSymbol};
        strat->requirements.bar_timeframes = {Timeframe::kH1};
        strat->requirements.warmup_bars = 3;
        strat->orders_on_start = 1;
        strat->on_fill = [&] { filled.set_value(); };

        strategy::RunnerOptions opts;
        opts.fill_backstop_interval = std::chrono::milliseconds(0);
        opts.fill_poll_interval = std::chrono::milliseconds(10);
        auto local_runner = std::make_unique<strategy::Runner>(
            local_data, local_venue, std::move(strat_owner), opts,
            [] { return Hour(5); });

        auto started = strat->started.get_future();
        std::thread run_thread([&] { result = local_runner->Run(); });
        started.wait();

        // Give StartPoller a moment to park in wait() with fill_backstop == 0,
        // then publish the order and push the pre-start fill.
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        local_venue->reject_category.reset();
        local_venue->open_orders = {found};
        local_venue->order_states["late-1"] = found;
        local_venue->pushed(trading::ExecutionUpdate{.fill = early});
        EXPECT_EQ(filled_future.wait_for(std::chrono::seconds(2)),
                  std::future_status::ready);

        local_runner->Stop();
        run_thread.join();
        ASSERT_OK(result);
        EXPECT_EQ(strat->fills,
                  (std::vector<std::string>{"pushed-unanswered"}));
    }
}

// A fill after the start whose ownership cannot be checked (the venue's order
// lookup failing) is retried at the usual polls, the backstop while the
// stream is live: only one stamped before the start, which kFillStartLead
// bounds, is looked at again at fill_poll_interval.
TEST_F(RunnerTest, AnUnverifiedFillAfterTheStartKeepsTheBackstopPollRate) {
    LogCapture captured;
    auto local_data = std::make_shared<FakeDataSource>();
    for (int h = 0; h <= 10; ++h) {
        local_data->history.push_back(BarAt(h));
    }
    auto local_venue = std::make_shared<RecordingVenue>();
    local_venue->pushes = true;
    local_venue->pushes_live_on_subscribe = true;
    local_venue->shared_account_fills = true;
    local_venue->get_order_error = ErrorCategory::kTimeout;

    // The run starts at Hour(5) + 1 min (its clock); the fill is after it.
    types::Fill later = FillAt("pushed-unverified", 5);
    later.time += std::chrono::minutes(2);
    later.order_id = "unknown-order";
    later.side = types::Side::kBuy;

    auto strat_owner = std::make_unique<RecordingStrategy>();
    auto* strat = strat_owner.get();
    strat->requirements.symbols = {kSymbol};
    strat->requirements.bar_timeframes = {Timeframe::kH1};
    strat->requirements.warmup_bars = 3;

    strategy::RunnerOptions opts;
    opts.fill_backstop_interval = std::chrono::seconds(30);
    opts.fill_poll_interval = std::chrono::milliseconds(10);
    auto local_runner = std::make_unique<strategy::Runner>(
        local_data, local_venue, std::move(strat_owner), opts,
        [] { return Hour(5) + std::chrono::minutes(1); });

    auto started = strat->started.get_future();
    std::thread run_thread([&] { result = local_runner->Run(); });
    started.wait();
    local_venue->pushed(trading::ExecutionUpdate{.fill = later});
    // Once the runner has found it cannot check the fill, and the start's
    // catch-up poll has settled, count.
    const auto checked_by =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!captured.Saw("could not verify whether fill 'pushed-unverified'") &&
           std::chrono::steady_clock::now() < checked_by) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(
        captured.Saw("could not verify whether fill 'pushed-unverified'"));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const int before = local_venue->get_fills_calls.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    // At fill_poll_interval this would be some 30 polls.
    EXPECT_LE(local_venue->get_fills_calls.load() - before, 1);

    local_runner->Stop();
    run_thread.join();
    ASSERT_OK(result);
    EXPECT_GT(local_venue->get_order_calls, 0);  // its ownership was checked
    EXPECT_TRUE(strat->fills.empty());
}

// A held-back pre-start fill whose polls fail from the end of the lead on is
// looked at again until a poll reads the fills and drops it, even with the
// stream live and fill_backstop_interval off, where nothing else would poll.
TEST_F(RunnerTest, APreStartFillIsDroppedOnceAPollAfterTheLeadSucceeds) {
    LogCapture captured;
    auto local_data = std::make_shared<FakeDataSource>();
    for (int h = 0; h <= 10; ++h) {
        local_data->history.push_back(BarAt(h));
    }
    auto local_venue = std::make_shared<RecordingVenue>();
    local_venue->pushes = true;
    local_venue->pushes_live_on_subscribe = true;

    types::Fill early = FillAt("held-pre-start", 5);
    early.time -= std::chrono::seconds(5);
    early.order_id = "unknown-order";
    early.side = types::Side::kBuy;
    local_venue->fills = {early};

    auto strat_owner = std::make_unique<RecordingStrategy>();
    auto* strat = strat_owner.get();
    strat->requirements.symbols = {kSymbol};
    strat->requirements.bar_timeframes = {Timeframe::kH1};
    strat->requirements.warmup_bars = 3;

    strategy::RunnerOptions opts;
    opts.fill_backstop_interval = std::chrono::milliseconds(0);
    opts.fill_poll_interval = std::chrono::milliseconds(10);
    std::atomic<bool> lead_over{false};
    auto local_runner = std::make_unique<strategy::Runner>(
        local_data, local_venue, std::move(strat_owner), opts, [&lead_over] {
            return lead_over.load()
                       ? Hour(5) + strategy::Runner::kFillStartLead +
                             std::chrono::seconds(1)
                       : Hour(5);
        });

    auto started = strat->started.get_future();
    std::thread run_thread([&] { result = local_runner->Run(); });
    started.wait();
    // Pushed, the fill is held while the lead lasts (nothing else polls:
    // the stream is live and the backstop off); then the polls fail across
    // its end, so no poll that read the fills could have dropped it.
    local_venue->pushed(trading::ExecutionUpdate{.fill = early});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    local_venue->fail_fills = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    lead_over = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_FALSE(captured.Saw("stamped before the start"));
    local_venue->fail_fills = false;

    bool dropped = false;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        if (captured.Saw("stamped before the start")) {
            dropped = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(dropped);

    local_runner->Stop();
    run_thread.join();
    ASSERT_OK(result);
    EXPECT_TRUE(strat->fills.empty());
}

// market_maker reports its starting balance as held but adopts none of it:
// the gate neither counts nor closes coins the strategy did not take over.
TEST_F(RunnerTest, TheGateLeavesAStartingBalanceTheStrategyDidNotAdopt) {
    using kestrel::testing::D;
    options.risk = trading::RiskLimits{};
    options.risk->max_loss_per_position = D("1");
    options.risk->watch_interval = std::chrono::milliseconds(0);
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
    strategy->held =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("2")}};
    Build();
    ASSERT_OK(runner->Begin());
    auto gate = runner->RiskGate();
    gate->NoteReferencePrice(kSymbol, D("1"));  // far below the start's 4
    EXPECT_TRUE(venue->orders.empty());

    ASSERT_OK(gate->Halt("test"));
    types::OrderRequest sell;
    sell.symbol = kSymbol;
    sell.side = types::Side::kSell;
    sell.type = types::OrderType::kLimit;
    sell.quantity = D("1");
    sell.limit_price = D("4");
    EXPECT_FALSE(gate->PlaceOrder(sell));
    runner->End();
}

// On a live venue, which shares the account's fills, an earlier run's fill in
// the lead fails the ownership check (its client order ID is another run's).
TEST_F(RunnerTest, AnEarlierRunsFillStampedBeforeTheStartIsForeign) {
    using kestrel::testing::D;
    venue->shared_account_fills = true;
    venue->client_id_prefix = "kst-2-abcd-";
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = D("10");
    types::Fill earlier = FillAt("earlier", 5);
    earlier.time -= std::chrono::seconds(5);
    earlier.order_id = "earlier-run-order";
    earlier.client_order_id = "kst-1-wxyz-7";
    earlier.side = types::Side::kBuy;
    earlier.fee = D("10");
    earlier.fee_asset = "USD";
    venue->fills = {earlier};

    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->fills.empty());

    auto gate = runner->RiskGate();
    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = types::Side::kBuy;
    buy.type = types::OrderType::kLimit;
    buy.quantity = D("1");
    buy.limit_price = D("10");
    ASSERT_OK(gate->PlaceOrder(buy));
    runner->End();
}

TEST_F(RunnerTest,
       AccountSymbolsShareWalletBalanceWithoutStealingOrWarningOnOtherBases) {
    using kestrel::testing::D;
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    LogCapture warns;
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = log;
    options.pnl_interval = std::chrono::milliseconds(0);
    options.account_symbols = {"ZEC/USD", "ZEC/USDT", "BTC/USD"};

    strategy->requirements.symbols = {"ZEC/USD"};
    types::Fill usd_buy = FillAt("m-usd", 3);
    usd_buy.symbol = "ZEC/USD";
    usd_buy.side = Side::kBuy;
    usd_buy.quantity = D("1");
    usd_buy.price = D("100");
    types::Fill usdt_buy = FillAt("m-usdt", 4);
    usdt_buy.symbol = "ZEC/USDT";
    usdt_buy.side = Side::kBuy;
    usdt_buy.quantity = D("1");
    usdt_buy.price = D("110");

    options.starting_fills = [&](trading::TradingVenue&, const Clock& clock) {
        return types::Result<StartingFills>(
            StartingFills{clock(), {usd_buy, usdt_buy}});
    };
    venue->balances.push_back(types::Balance{"ZEC", D("2"), D("2"), {}});
    venue->balances.push_back(types::Balance{"BTC", D("5"), D("5"), {}});

    Build();
    ASSERT_OK(runner->Begin());
    runner->End();

    EXPECT_FALSE(warns.Saw("starting cost basis"));
    ASSERT_EQ(log->snapshots.size(), 1u);
    ASSERT_EQ(log->snapshots[0].second.size(), 1u);
    const auto& row = log->snapshots[0].second.at(0);
    EXPECT_EQ(row.symbol, "ZEC/USD");
    EXPECT_EQ(row.quantity, D("1"));
    EXPECT_EQ(row.average_price, D("100"));
}

TEST_F(RunnerTest,
       StartupReferencePriceFollowsFreshnessAndMarksTheRecorderOnlyWhenFresh) {
    using kestrel::testing::D;
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    auto run_for_avg =
        [&](std::function<void()> setup,
            std::shared_ptr<kestrel::testing::FakeTradeLog>& log_out) {
            data = std::make_shared<FakeDataSource>();
            data->history = {BarAt(2), BarAt(3), BarAt(4)};
            venue = std::make_shared<RecordingVenue>();
            venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
            log_out = std::make_shared<kestrel::testing::FakeTradeLog>();
            options = strategy::RunnerOptions{};
            options.trade_log = log_out;
            options.pnl_interval = std::chrono::milliseconds(0);
            options.starting_fills = [](trading::TradingVenue&,
                                        const Clock& clock) {
                return types::Result<StartingFills>(StartingFills{clock(), {}});
            };
            auto strat = std::make_unique<RecordingStrategy>();
            strategy = strat.get();
            strategy->requirements.symbols = {kSymbol};
            strategy->requirements.bar_timeframes = {Timeframe::kH1};
            strategy->requirements.warmup_bars = 3;
            setup();
            runner = std::make_unique<strategy::Runner>(
                data, venue, std::move(strat), options, [] { return Hour(5); });
            ASSERT_OK(runner->Begin());
            runner->End();
        };

    // 1) Pending live quote (mid 11) beats fresh warmup bar (close 4).
    {
        std::shared_ptr<kestrel::testing::FakeTradeLog> log;
        run_for_avg(
            [&] {
                options.risk = trading::RiskLimits{};
                options.risk->max_order_notional = D("10");
                options.risk->max_price_age = std::chrono::seconds(5);
                strategy->requirements.quotes = true;
                types::Quote q;
                q.symbol = kSymbol;
                q.bid = D("10");
                q.ask = D("12");
                data->quote_on_subscribe = q;
            },
            log);
        ASSERT_EQ(log->snapshots.size(), 1u);
        EXPECT_EQ(log->snapshots[0].second.at(0).average_price, D("11"));
        EXPECT_EQ(log->snapshots[0].second.at(0).mark_price, D("11"));
    }

    // 2) Stale warmup bar (1d bar closing 24h ago, price 99) is skipped in
    // favor of a fresh M1 bar (price 7).
    {
        std::shared_ptr<kestrel::testing::FakeTradeLog> log;
        run_for_avg(
            [&] {
                strategy->requirements.bar_timeframes = {Timeframe::kD1};
                strategy->requirements.warmup_bars = 1;
                types::Bar stale_d1;
                stale_d1.open_time = Hour(5) - std::chrono::hours(48);
                stale_d1.open = stale_d1.high = stale_d1.low = stale_d1.close =
                    D("99");
                data->bars_by_timeframe[Timeframe::kD1] = {stale_d1};
                types::Bar fresh_m1;
                fresh_m1.open_time = Hour(5) - std::chrono::minutes(5);
                fresh_m1.open = fresh_m1.high = fresh_m1.low = fresh_m1.close =
                    D("7");
                data->bars_by_timeframe[Timeframe::kM1] = {fresh_m1};
            },
            log);
        ASSERT_EQ(log->snapshots.size(), 1u);
        EXPECT_EQ(log->snapshots[0].second.at(0).average_price, D("7"));
    }

    // 3) Empty M1 falls through to H1 (price 8), and bar-derived marks do NOT
    // stamp a fresh reference price onto the risk gate.
    {
        std::shared_ptr<kestrel::testing::FakeTradeLog> log;
        run_for_avg(
            [&] {
                options.risk = trading::RiskLimits{};
                options.risk->max_order_notional = D("100");
                strategy->requirements.warmup_bars = 0;
                data->bars_by_timeframe[Timeframe::kM1] = {};
                types::Bar h1 = BarAt(4);
                h1.close = D("8");
                data->bars_by_timeframe[Timeframe::kH1] = {h1};
            },
            log);
        ASSERT_EQ(log->snapshots.size(), 1u);
        EXPECT_EQ(log->snapshots[0].second.at(0).average_price, D("8"));
        types::OrderRequest mkt;
        mkt.symbol = kSymbol;
        mkt.side = Side::kBuy;
        mkt.type = OrderType::kMarket;
        mkt.quantity = D("1");
        auto rejected = runner->RiskGate()->PlaceOrder(mkt);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_NE(rejected.error().message.find("no current price"),
                  std::string::npos);
    }

    // 5) An H1 close from 10 hours ago still values the excess (cost basis
    // 6), but is too old to mark the recorder's P&L with, whether or not
    // Warmup() loaded that bar.
    for (std::size_t warmup : {0u, 1u}) {
        std::shared_ptr<kestrel::testing::FakeTradeLog> log;
        run_for_avg(
            [&] {
                strategy->requirements.warmup_bars = warmup;
                data->history.clear();
                data->bars_by_timeframe[Timeframe::kM1] = {};
                types::Bar old_h1;
                old_h1.open_time = Hour(5) - std::chrono::hours(10);
                old_h1.open = old_h1.high = old_h1.low = old_h1.close = D("6");
                data->bars_by_timeframe[Timeframe::kH1] = {old_h1};
            },
            log);
        ASSERT_EQ(log->snapshots.size(), 1u) << warmup;
        const auto& row = log->snapshots[0].second.at(0);
        EXPECT_EQ(row.average_price, D("6")) << warmup;
        EXPECT_FALSE(row.mark_price.has_value()) << warmup;
        EXPECT_FALSE(row.unrealized.has_value()) << warmup;
    }

    // 4) With no quote, M1, or H1 mark at all, unpriced excess stays out of
    // starting positions.
    {
        std::shared_ptr<kestrel::testing::FakeTradeLog> log;
        run_for_avg(
            [&] {
                strategy->requirements.warmup_bars = 0;
                data->history.clear();
            },
            log);
        EXPECT_TRUE(log->snapshots.empty());
    }
}

TEST_F(RunnerTest,
       StartingFillsAndBalanceErrorsOnlyWarnAndSkipPaperAndGateOnlyRuns) {
    using kestrel::testing::D;
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    const auto make_runner = [&] {
        auto strat = std::make_unique<RecordingStrategy>();
        strat->requirements.symbols = {kSymbol};
        strat->requirements.bar_timeframes = {Timeframe::kH1};
        strat->requirements.warmup_bars = 3;
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(strat), options, [] { return Hour(5); });
    };

    // PaperTradingVenue never calls starting_fills, even if set.
    {
        trading::PaperOptions paper_opts;
        paper_opts.initial_balances = {{"USD", D("1000")}, {"BTC", D("1")}};
        auto paper = std::make_shared<trading::PaperTradingVenue>(
            data, paper_opts, [] { return Hour(5); });
        bool called = false;
        options.risk = trading::RiskLimits{};
        options.risk->max_open_orders = 5;
        options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
        options.starting_fills = [&](trading::TradingVenue&, const Clock& c) {
            called = true;
            return types::Result<StartingFills>(StartingFills{c(), {}});
        };
        auto strat = std::make_unique<RecordingStrategy>();
        strat->requirements.symbols = {kSymbol};
        strat->requirements.bar_timeframes = {Timeframe::kH1};
        runner = std::make_unique<strategy::Runner>(
            data, paper, std::move(strat), options, [] { return Hour(5); });
        ASSERT_OK(runner->Begin());
        EXPECT_FALSE(called);
        runner->End();
    }

    // With the risk gate on and no recorder, starting_fills is skipped when
    // the strategy cannot adopt, and called when it may adopt so the gate gets
    // the fill-history cost.
    {
        options = strategy::RunnerOptions{};
        options.risk = trading::RiskLimits{};
        options.risk->max_daily_loss = D("50");
        bool called = false;
        options.starting_fills = [&](trading::TradingVenue&, const Clock& c) {
            called = true;
            return types::Result<StartingFills>(StartingFills{c(), {}});
        };
        make_runner();
        ASSERT_OK(runner->Begin());
        EXPECT_FALSE(called);
        runner->End();

        auto adopting = std::make_unique<RecordingStrategy>();
        adopting->requirements.symbols = {kSymbol};
        adopting->requirements.bar_timeframes = {Timeframe::kH1};
        adopting->requirements.warmup_bars = 3;
        adopting->adopted = {{kSymbol, D("1")}};
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(adopting), options, [] { return Hour(5); });
        ASSERT_OK(runner->Begin());
        EXPECT_TRUE(called);
        runner->End();
    }
    // With the gate and a recorder, a starting_fills or GetBalances failure
    // only warns: the starting cost basis is the recorder's alone.
    {
        LogCapture warns;
        options = strategy::RunnerOptions{};
        options.risk = trading::RiskLimits{};
        options.risk->max_daily_loss = D("50");
        options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
        options.starting_fills = [](trading::TradingVenue&, const Clock&) {
            return types::Result<StartingFills>(
                types::MakeError(ErrorCategory::kNetwork, "db down"));
        };
        make_runner();
        ASSERT_OK(runner->Begin());
        EXPECT_TRUE(warns.Saw("without stored account fills"));
        runner->End();
    }
    {
        LogCapture warns;
        options = strategy::RunnerOptions{};
        options.risk = trading::RiskLimits{};
        options.risk->max_daily_loss = D("50");
        options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
        options.starting_fills = [](trading::TradingVenue&, const Clock& c) {
            return types::Result<StartingFills>(StartingFills{c(), {}});
        };
        venue->fail_balances = true;
        make_runner();
        ASSERT_OK(runner->Begin());
        EXPECT_TRUE(warns.Saw("without the starting balances"));
        runner->End();
        venue->fail_balances = false;
    }

    // Recorder-only warns and continues on starting_fills or GetBalances
    // failure.
    {
        LogCapture warns;
        options = strategy::RunnerOptions{};
        options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
        options.starting_fills = [](trading::TradingVenue&, const Clock&) {
            return types::Result<StartingFills>(
                types::MakeError(ErrorCategory::kNetwork, "db down"));
        };
        make_runner();
        ASSERT_OK(runner->Begin());
        EXPECT_TRUE(warns.Saw("without stored account fills"));
        runner->End();
    }
    {
        LogCapture warns;
        options = strategy::RunnerOptions{};
        options.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
        options.starting_fills = [](trading::TradingVenue&, const Clock& c) {
            return types::Result<StartingFills>(StartingFills{c(), {}});
        };
        venue->fail_balances = true;
        make_runner();
        ASSERT_OK(runner->Begin());
        EXPECT_TRUE(warns.Saw("without the starting balances"));
        runner->End();
        venue->fail_balances = false;
    }
}

TEST_F(RunnerTest, APriorLossInTheHistoryNeitherBlocksTheGateNorIsRecorded) {
    using kestrel::testing::D;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = log;
    options.pnl_interval = std::chrono::milliseconds(0);
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = D("50");

    // BUY 10 @ 80, SELL 10 @ 20 (flat at -600, past max_daily_loss), BUY 3 @
    // 100, SELL 1 @ 110: 2 BTC @ 100 (an all-buy average would be 84.62).
    const auto fill = [](const char* id, int hour, Side side,
                         const char* quantity, const char* price) {
        types::Fill f = FillAt(id, hour);
        f.side = side;
        f.quantity = D(quantity);
        f.price = D(price);
        return f;
    };
    const std::vector<types::Fill> history = {
        fill("h1", 1, Side::kBuy, "10", "80"),
        fill("h2", 2, Side::kSell, "10", "20"),
        fill("h3", 3, Side::kBuy, "3", "100"),
        fill("h4", 4, Side::kSell, "1", "110"),
    };
    options.starting_fills = [&](trading::TradingVenue&,
                                 const strategy::RunnerOptions::Clock& clock) {
        return types::Result<StartingFills>(StartingFills{clock(), history});
    };
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};

    Build();
    ASSERT_OK(runner->Begin());
    auto gate = runner->RiskGate();
    ASSERT_NE(gate, nullptr);
    gate->NoteReferencePrice(kSymbol, D("100"));
    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = Side::kBuy;
    buy.type = OrderType::kLimit;
    buy.quantity = D("0.1");
    buy.limit_price = D("100");
    ASSERT_OK(gate->PlaceOrder(buy));  // not blocked by the -590

    // Selling 1 of the 2 @ 120 records +20 against the replayed 100.
    venue->fills = {fill("in-run-sell", 6, Side::kSell, "1", "120")};
    EXPECT_TRUE(runner->Drain());
    runner->End();
    ASSERT_FALSE(log->snapshots.empty());
    const auto& row = log->snapshots.back().second.at(0);
    EXPECT_EQ(row.quantity, D("1"));
    EXPECT_EQ(row.average_price, D("100"));
    EXPECT_EQ(row.realized, D("20"));
}

TEST_F(RunnerTest, CountsFillsFromAfterThePositionsWereRead) {
    using kestrel::testing::D;
    // A venue that reports positions (as Schwab does): a fill landing while
    // they are read is already in them, so it is not polled as a new fill.
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = log;
    options.pnl_interval = std::chrono::milliseconds(0);
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = D("50");
    auto now = std::make_shared<types::Timestamp>(Hour(5));
    types::Fill during = FillAt("during-read", 5);
    during.time += std::chrono::milliseconds(500);
    during.side = Side::kBuy;
    during.quantity = D("1");
    during.price = D("100");
    venue->fills = {during};
    venue->positions = {types::Position{kSymbol, D("1"), D("100"), D("0")}};
    venue->on_get_positions = [now] {
        *now = Hour(5) + std::chrono::seconds(1);
    };
    auto strat = std::make_unique<RecordingStrategy>();
    strategy = strat.get();
    strategy->requirements.symbols = {kSymbol};
    strategy->requirements.bar_timeframes = {Timeframe::kH1};
    strategy->requirements.warmup_bars = 3;
    runner = std::make_unique<strategy::Runner>(data, venue, std::move(strat),
                                                options, [now] { return *now; });
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->fills.empty());
    EXPECT_TRUE(log->fills.empty());
    runner->End();
    ASSERT_FALSE(log->snapshots.empty());
    EXPECT_EQ(log->snapshots.back().second.at(0).quantity, D("1"));
}

TEST_F(RunnerTest, LeavesOrdersOpenOnStopUnlessAsked) {
    Build();
    ASSERT_OK(runner->Begin());
    venue->open_orders = {
        OpenOrder("entry", Side::kBuy, OrderType::kStop, "1")};
    runner->End();
    EXPECT_TRUE(venue->cancels.empty());
}

TEST_F(RunnerTest, DoesNotStartWhenOpenOrdersCannotBeCancelled) {
    venue->fail_cancel_all = true;
    Build();
    auto r = runner->Begin();
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().category, ErrorCategory::kNetwork);
    EXPECT_NE(r.error().message.find("left open"), std::string::npos);
    EXPECT_EQ(data->stops.load(), 0);  // nothing was subscribed
    EXPECT_FALSE(strategy->stopped);
    runner->End();  // does nothing: Begin failed
}

TEST_F(RunnerTest, FailsWithoutSymbols) {
    strategy->requirements.symbols.clear();
    Build();
    auto r = runner->Run();
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().category, ErrorCategory::kInvalidArgument);
}

TEST_F(RunnerTest, FailsWhenSubscribedToNothing) {
    strategy->requirements.bar_timeframes.clear();
    Build();
    auto r = runner->Run();
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().category, ErrorCategory::kInvalidArgument);
}

TEST_F(RunnerTest, FailsWhenTheStreamCannotBeOpened) {
    data->fail_stream_bars = true;
    Build();
    auto r = runner->Run();
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().category, ErrorCategory::kNotImplemented);
}

TEST_F(RunnerTest, FailsAndClosesStreamsWhenWarmupFails) {
    data->fail_get_bars = true;
    Build();
    auto r = runner->Run();
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().category, ErrorCategory::kNetwork);
    EXPECT_FALSE(strategy->stopped);  // never started
}

// A market open from 01:00 to 06:00 UTC every day.
class DailyCalendar : public types::TradingCalendar {
   public:
    std::optional<types::TradingDay> On(
        std::chrono::year_month_day date) const override {
        const types::Timestamp day{std::chrono::sys_days{date}};
        return types::TradingDay{
            day + std::chrono::hours(1), day + std::chrono::hours(1),
            day + std::chrono::hours(6), day + std::chrono::hours(6)};
    }
    std::chrono::year_month_day DateAt(types::Timestamp t) const override {
        return std::chrono::year_month_day{
            std::chrono::floor<std::chrono::days>(t)};
    }
};

// A daily bar that has not come half an hour (late_bar_error) after its
// day ended is one error (the alerts send it), and its coming is logged.
TEST_F(RunnerTest, ADailyBarLateByMinutesIsOneError) {
    kestrel::testing::ErrorLines errors;
    LogCapture log;
    const auto day = [](int d) { return Hour(24 * d); };
    data->history.clear();
    for (int d = 0; d < 5; ++d) {
        types::Bar bar = BarAt(0);
        bar.open_time = day(d);
        data->history.push_back(bar);
    }
    strategy->requirements.bar_timeframes = {Timeframe::kD1};
    options.fill_poll_interval = std::chrono::milliseconds(10);
    std::atomic<std::int64_t> clock_ms{
        types::ToEpochMillis(day(5) + std::chrono::minutes(1))};
    const auto set = [&](types::Timestamp t) {
        clock_ms = types::ToEpochMillis(t);
    };
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options,
        [&clock_ms] { return types::FromEpochMillis(clock_ms.load()); });
    auto started = strategy->started.get_future();
    thread = std::thread([this] { result = runner->Run(); });
    started.wait();
    const auto settle = [] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    };
    const std::string late = "no 1d bar for BTC/USD";

    // The warm-up ends with day 4's bar; day 5's, which closes at day 6's
    // start, never comes.
    set(day(6) + std::chrono::minutes(29));
    settle();
    EXPECT_EQ(errors.Count(late), 0u);
    set(day(6) + std::chrono::minutes(30));
    settle();
    EXPECT_EQ(errors.Count(late + " 30 min after it closed at"), 1u);
    set(day(6) + std::chrono::hours(2));
    settle();
    EXPECT_EQ(errors.Count(late), 1u);  // once

    types::Bar bar = BarAt(0);
    bar.open_time = day(5);
    data->bar_callback(kSymbol, Timeframe::kD1, bar);
    settle();
    EXPECT_TRUE(log.Saw("1d bars for BTC/USD again"));
    Finish();
}

// In winter US equity after-hours ends at 01:00 UTC the next day, but neither
// Saturday nor a holiday has a daily candle (or a gap to backfill), even with
// extended_hours.
TEST_F(RunnerTest,
       ADailyBarExpectsNoneOnAWinterHolidayOrWeekendWithExtendedHours) {
    using namespace std::chrono;
    kestrel::testing::ErrorLines errors;
    data->hours = std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), true);
    data->history.clear();
    // Wednesday Nov 27 2024, before Thanksgiving (EST: after-hours runs to
    // 2024-11-28T01:00Z on Thanksgiving Day).
    types::Bar wed = BarAt(0);
    wed.open_time = types::Timestamp(sys_days(2024y / November / 27));
    data->history.push_back(wed);
    strategy->requirements.warmup_bars = 1;
    strategy->requirements.bar_timeframes = {Timeframe::kD1};
    options.fill_poll_interval = milliseconds(10);
    std::atomic<std::int64_t> clock_ms{types::ToEpochMillis(
        types::Timestamp(sys_days(2024y / November / 28)) + minutes(10))};
    const auto set = [&](types::Timestamp t) {
        clock_ms = types::ToEpochMillis(t);
    };
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options,
        [&clock_ms] { return types::FromEpochMillis(clock_ms.load()); });
    auto started = strategy->started.get_future();
    thread = std::thread([this] { result = runner->Run(); });
    started.wait();
    const std::size_t warmup_fetches = data->get_bars_ranges.size();
    const auto settle = [] { std::this_thread::sleep_for(milliseconds(100)); };
    const std::string late = "no 1d bar for BTC/USD";

    // Past Friday 00:30 UTC: no Thanksgiving bar was due, and Black Friday's
    // daily bar avoids a gap backfill over closed Thanksgiving.
    set(types::Timestamp(sys_days(2024y / November / 29)) + hours(1));
    settle();
    EXPECT_EQ(errors.Count(late), 0u);
    types::Bar fri = BarAt(0);
    fri.open_time = types::Timestamp(sys_days(2024y / November / 29));
    data->bar_callback(kSymbol, Timeframe::kD1, fri);
    settle();
    EXPECT_EQ(data->get_bars_ranges.size(), warmup_fetches);

    // Past Sunday 00:30 UTC and Monday open: no weekend bar due, and Monday's
    // daily bar does not backfill the weekend either.
    set(types::Timestamp(sys_days(2024y / December / 1)) + hours(1));
    settle();
    EXPECT_EQ(errors.Count(late), 0u);
    types::Bar mon = BarAt(0);
    mon.open_time = types::Timestamp(sys_days(2024y / December / 2));
    data->bar_callback(kSymbol, Timeframe::kD1, mon);
    settle();
    EXPECT_EQ(data->get_bars_ranges.size(), warmup_fetches);

    // Tuesday Dec 3's daily bar closes at Wednesday 00:00 UTC.
    set(types::Timestamp(sys_days(2024y / December / 4)) + minutes(29));
    settle();
    EXPECT_EQ(errors.Count(late), 0u);
    set(types::Timestamp(sys_days(2024y / December / 4)) + minutes(30));
    settle();
    EXPECT_EQ(errors.Count(late + " 30 min after it closed at"), 1u);
    Finish();
}

// Records the session hooks and what the context said at each.
class SessionStrategy : public strategy::Strategy {
   public:
    std::string_view Name() const override { return "session"; }
    Requirements Needs() const override {
        Requirements r;
        r.symbols = {kSymbol};
        r.quotes = quotes;
        if (!quotes) {
            r.bar_timeframes = {types::Timeframe::kH1};
        }
        return r;
    }
    void OnStart(strategy::Context& context) override {
        if (on_start) {
            on_start();
        }
        hooks.push_back("start");
        open_at_start = context.MarketOpen();
        session_at_start = context.CurrentOrNextSession();
        order_at_start = Place(context);
    }
    void OnSessionOpen(strategy::Context& context) override {
        hooks.push_back("open");
        times.push_back(context.Now());
        order_at_open = Place(context);
        if (on_open) {
            on_open();
        }
    }
    void OnBar(strategy::Context&, const types::Symbol&, types::Timeframe,
               const types::Bar&) override {
        if (on_bar) {
            on_bar();
        }
    }
    void OnSessionClosing(strategy::Context& context,
                          types::Timestamp close) override {
        hooks.push_back("closing");
        times.push_back(context.Now());
        closes.push_back(close);
    }

    bool quotes = true;              // false: a bar strategy
    std::function<void()> on_open;   // after an open is recorded
    std::function<void()> on_bar;
    std::function<void()> on_start;  // first thing in OnStart
    std::vector<std::string> hooks;
    std::vector<types::Timestamp> times;
    std::vector<types::Timestamp> closes;
    bool open_at_start = false;
    std::optional<types::MarketHours::Session> session_at_start;
    types::Result<types::OrderAcknowledgement> order_at_start =
        types::MakeError(ErrorCategory::kInternal, "not placed");
    types::Result<types::OrderAcknowledgement> order_at_open =
        types::MakeError(ErrorCategory::kInternal, "not placed");

   private:
    static types::Result<types::OrderAcknowledgement> Place(
        strategy::Context& context) {
        types::OrderRequest request;
        request.symbol = kSymbol;
        request.type = types::OrderType::kLimit;
        request.quantity = types::Decimal::FromInt(1);
        request.limit_price = types::Decimal::FromInt(10);
        return context.Venue().PlaceOrder(request);
    }
};

class RunnerSessionTest : public ::testing::Test {
   protected:
    RunnerSessionTest() {
        data->hours = std::make_shared<types::MarketHours>(
            std::make_shared<DailyCalendar>(), false);
        auto owner = std::make_unique<SessionStrategy>();
        strategy = owner.get();
        strategy_owner = std::move(owner);
    }
    void Build() {
        options.fill_poll_interval = std::chrono::milliseconds(0);
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(strategy_owner), options,
            [this] { return now; });
    }
    // Moves the clock to the next session event and drains.
    types::Timestamp Advance() {
        const auto due = runner->NextSessionEvent();
        EXPECT_TRUE(due.has_value());
        now = *due;
        runner->Drain();
        return now;
    }

    std::shared_ptr<FakeDataSource> data = std::make_shared<FakeDataSource>();
    std::shared_ptr<RecordingVenue> venue = std::make_shared<RecordingVenue>();
    std::unique_ptr<strategy::Strategy> strategy_owner;
    SessionStrategy* strategy = nullptr;
    strategy::RunnerOptions options;
    std::unique_ptr<strategy::Runner> runner;
    types::Timestamp now = Hour(0);  // before the day's 01:00 open
};

TEST_F(RunnerSessionTest,
       HooksAtTheOpenAndBeforeTheCloseAndOrdersOnlyWhenOpen) {
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_FALSE(strategy->open_at_start);
    ASSERT_TRUE(strategy->session_at_start);
    EXPECT_EQ(strategy->session_at_start->start, Hour(1));
    EXPECT_EQ(strategy->session_at_start->end, Hour(6));
    // Closed: refused before the venue.
    ASSERT_FALSE(strategy->order_at_start);
    EXPECT_EQ(strategy->order_at_start.error().category,
              ErrorCategory::kRejected);
    EXPECT_NE(strategy->order_at_start.error().message.find("market closed"),
              std::string::npos);
    EXPECT_EQ(venue->attempts, 0);

    EXPECT_EQ(Advance(), Hour(1));  // the open
    EXPECT_TRUE(strategy->order_at_open.has_value());
    EXPECT_EQ(venue->attempts, 1);
    EXPECT_EQ(Advance(), Hour(6) - std::chrono::minutes(5));  // closing
    EXPECT_EQ(Advance(), Hour(6));  // over: the next day's is found
    EXPECT_EQ(Advance(), Hour(25));
    EXPECT_EQ(strategy->hooks,
              (std::vector<std::string>{"start", "open", "closing", "open"}));
    EXPECT_EQ(strategy->closes, std::vector<types::Timestamp>{Hour(6)});
    // Cancels pass while closed.
    now = Hour(7);
    EXPECT_TRUE(venue->CancelAll().has_value());
    runner->End();
}

TEST_F(RunnerSessionTest, StartingInASessionCallsNoOpenButTheClosingIfDue) {
    now = Hour(3);  // mid-session: no OnSessionOpen for it
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(strategy->open_at_start);
    EXPECT_TRUE(strategy->order_at_start.has_value());
    EXPECT_EQ(Advance(), Hour(6) - std::chrono::minutes(5));
    EXPECT_EQ(strategy->hooks, (std::vector<std::string>{"start", "closing"}));
    runner->End();

    // Started inside the closing window: OnSessionClosing right after
    // OnStart.
    auto owner = std::make_unique<SessionStrategy>();
    strategy = owner.get();
    strategy_owner = std::move(owner);
    now = Hour(6) - std::chrono::minutes(2);
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_EQ(strategy->hooks, (std::vector<std::string>{"start", "closing"}));
    runner->End();
}

TEST_F(RunnerSessionTest, AZeroLeadStillCallsTheClosingJustBeforeTheClose) {
    options.session_closing_lead = std::chrono::milliseconds(0);
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_EQ(Advance(), Hour(1));
    EXPECT_EQ(Advance(), Hour(6) - std::chrono::milliseconds(1));
    EXPECT_EQ(strategy->hooks,
              (std::vector<std::string>{"start", "open", "closing"}));
    runner->End();
}

// Run() wakes for a session event by itself, with no other event to wake it:
// a session opens 200 ms after the start, by a clock that runs.
TEST_F(RunnerSessionTest, RunWakesForTheNextSessionHook) {
    const auto started = std::chrono::steady_clock::now();
    const types::Timestamp base = Hour(0);
    class SoonCalendar : public types::TradingCalendar {
       public:
        explicit SoonCalendar(types::Timestamp open) : mOpen(open) {}
        std::optional<types::TradingDay> On(
            std::chrono::year_month_day date) const override {
            if (date != DateAt(mOpen)) {
                return std::nullopt;
            }
            return types::TradingDay{mOpen, mOpen,
                                     mOpen + std::chrono::hours(1),
                                     mOpen + std::chrono::hours(1)};
        }
        std::chrono::year_month_day DateAt(types::Timestamp t) const override {
            return std::chrono::year_month_day{
                std::chrono::floor<std::chrono::days>(t)};
        }

       private:
        types::Timestamp mOpen;
    };
    data->hours = std::make_shared<types::MarketHours>(
        std::make_shared<SoonCalendar>(base + std::chrono::milliseconds(200)),
        false);
    options.fill_poll_interval = std::chrono::milliseconds(0);
    std::promise<void> opened;
    auto owner = std::make_unique<SessionStrategy>();
    strategy = owner.get();
    strategy->on_open = [&opened] { opened.set_value(); };
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(owner), options, [base, started] {
            return base +
                   std::chrono::duration_cast<types::Timestamp::duration>(
                       std::chrono::steady_clock::now() - started);
        });
    std::thread thread([this] { (void)runner->Run(); });
    const bool woke = opened.get_future().wait_for(std::chrono::seconds(5)) ==
                      std::future_status::ready;
    runner->Stop();
    thread.join();
    EXPECT_TRUE(woke);
    EXPECT_EQ(strategy->hooks, (std::vector<std::string>{"start", "open"}));
}

// Like DailyCalendar, but day 0's hours can change while the runner runs, as
// when Schwab's answer lands after the rules': open later, close earlier, or
// not trade at all.
class ChangingCalendar : public DailyCalendar {
   public:
    std::optional<types::TradingDay> On(
        std::chrono::year_month_day date) const override {
        auto day = DailyCalendar::On(date);
        if (date == std::chrono::year_month_day{std::chrono::sys_days{}}) {
            if (closed) {
                return std::nullopt;
            }
            day->open = day->pre_open = open;
            day->close = day->post_close = close;
        }
        return day;
    }
    types::Timestamp open = Hour(1);
    types::Timestamp close = Hour(6);
    bool closed = false;
};

TEST_F(RunnerSessionTest, ARestrictionLearnedAfterStartingMovesTheHooks) {
    auto calendar = std::make_shared<ChangingCalendar>();
    data->hours = std::make_shared<types::MarketHours>(calendar, false);
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_EQ(runner->NextSessionEvent(), Hour(1));
    // A delayed open, learned before it: the open hook moves to it.
    calendar->open = Hour(2);
    runner->Drain();
    EXPECT_EQ(Advance(), Hour(2));
    // An early close learned in the session: the closing hook comes before
    // it, not before the old close.
    calendar->close = Hour(3);
    now = Hour(2) + std::chrono::minutes(30);
    runner->Drain();
    EXPECT_EQ(Advance(), Hour(3) - std::chrono::minutes(5));
    EXPECT_EQ(strategy->closes, std::vector<types::Timestamp>{Hour(3)});
    runner->End();

    // A day that turns out closed: no hooks for it, the next day's instead.
    auto owner = std::make_unique<SessionStrategy>();
    strategy = owner.get();
    strategy_owner = std::move(owner);
    calendar->open = Hour(1);
    calendar->close = Hour(6);
    now = Hour(0);
    Build();
    ASSERT_OK(runner->Begin());
    calendar->closed = true;
    runner->Drain();
    EXPECT_EQ(runner->NextSessionEvent(), Hour(25));
    EXPECT_EQ(strategy->hooks, std::vector<std::string>{"start"});
    runner->End();
}

// Run() logs a quote feed gone quiet while the market is open, counting
// only open time, and logs it again when quotes come back.
TEST_F(RunnerSessionTest, AQuietQuoteFeedIsStaleOnlyWhileTheMarketIsOpen) {
    LogCapture log;
    std::atomic<std::int64_t> clock_ms{0};  // 00:00, before the 01:00 open
    const auto set = [&](types::Timestamp t) {
        clock_ms = types::ToEpochMillis(t);
    };
    options.fill_poll_interval = std::chrono::milliseconds(10);
    options.stale_quote_warning = std::chrono::minutes(1);
    std::promise<void> started;
    strategy->on_start = [&started] { started.set_value(); };
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options,
        [&clock_ms] { return types::FromEpochMillis(clock_ms.load()); });
    std::thread thread([this] { (void)runner->Run(); });
    started.get_future().wait();
    // The callback is set once OnStart has run.
    const auto settle = [] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    };

    set(Hour(0) + std::chrono::minutes(50));  // closed: not stale
    settle();
    set(Hour(1) + std::chrono::seconds(30));  // 30 s into the session
    settle();
    EXPECT_FALSE(log.Saw("no quote for"));
    set(Hour(1) + std::chrono::minutes(2));
    settle();
    EXPECT_TRUE(log.Saw("no quote for BTC/USD for 120 s of open market"));

    types::Quote quote;
    quote.symbol = kSymbol;
    data->quote_callback(quote);
    settle();
    EXPECT_TRUE(log.Saw("quotes for BTC/USD again, after 120 s of open"));
    runner->Stop();
    thread.join();
}

// Run() logs one error when no quote has come for any symbol for
// quote_stream_down of open market (the alerts send it), and a line when
// quotes come back.
TEST_F(RunnerSessionTest, AQuoteStreamDownForMinutesOfOpenMarketIsOneError) {
    kestrel::testing::ErrorLines errors;
    LogCapture log;
    std::atomic<std::int64_t> clock_ms{0};  // 00:00, before the 01:00 open
    const auto set = [&](types::Timestamp t) {
        clock_ms = types::ToEpochMillis(t);
    };
    options.fill_poll_interval = std::chrono::milliseconds(10);
    options.stale_quote_warning = std::chrono::milliseconds::zero();
    options.quote_stream_down = std::chrono::minutes(3);
    std::promise<void> started;
    strategy->on_start = [&started] { started.set_value(); };
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options,
        [&clock_ms] { return types::FromEpochMillis(clock_ms.load()); });
    std::thread thread([this] { (void)runner->Run(); });
    started.get_future().wait();
    const auto settle = [] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    };
    const std::string down = "no quotes for any symbol for";

    set(Hour(0) + std::chrono::minutes(50));  // closed: not counted
    settle();
    set(Hour(1) + std::chrono::minutes(2));
    settle();
    EXPECT_EQ(errors.Count(down), 0u);
    set(Hour(1) + std::chrono::minutes(3));
    settle();
    EXPECT_EQ(errors.Count(down + " 180 s of open market"), 1u);
    set(Hour(1) + std::chrono::minutes(10));
    settle();
    EXPECT_EQ(errors.Count(down), 1u);  // once

    types::Quote quote;
    quote.symbol = kSymbol;
    data->quote_callback(quote);
    settle();
    EXPECT_TRUE(log.Saw("quotes again, after 600 s of open market"));
    runner->Stop();
    thread.join();
}

// With max_quote_age, the gate refuses entries in a symbol whose quotes
// have stopped, until they come back; the warning can be off.
TEST_F(RunnerSessionTest, StaleQuotesPauseEntriesThroughTheRiskGate) {
    LogCapture log;
    std::atomic<std::int64_t> clock_ms{types::ToEpochMillis(Hour(1))};
    const auto set = [&](types::Timestamp t) {
        clock_ms = types::ToEpochMillis(t);
    };
    options.fill_poll_interval = std::chrono::milliseconds(10);
    options.stale_quote_warning = std::chrono::milliseconds::zero();
    options.risk = trading::RiskLimits{};
    options.risk->max_quote_age = std::chrono::minutes(1);
    std::promise<void> started;
    strategy->on_start = [&started] { started.set_value(); };
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options,
        [&clock_ms] { return types::FromEpochMillis(clock_ms.load()); });
    std::thread thread([this] { (void)runner->Run(); });
    started.get_future().wait();
    const auto settle = [] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    };
    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = types::Side::kBuy;
    buy.type = types::OrderType::kMarket;
    buy.quantity = kestrel::testing::D("1");

    // Both sides, before the gap: they do not count after it.
    types::Quote before;
    before.symbol = kSymbol;
    before.bid = kestrel::testing::D("99");
    before.ask = kestrel::testing::D("100");
    settle();
    data->quote_callback(before);
    settle();
    set(Hour(1) + std::chrono::seconds(70));
    settle();
    EXPECT_TRUE(log.Saw("risk gate refuses new positions in it"));
    EXPECT_FALSE(runner->RiskGate()->PlaceOrder(buy));

    // The bid alone is no price to buy at.
    types::Quote quote;
    quote.symbol = kSymbol;
    quote.bid = kestrel::testing::D("99");
    data->quote_callback(quote);
    settle();
    EXPECT_FALSE(log.Saw("entries allowed"));
    EXPECT_FALSE(runner->RiskGate()->PlaceOrder(buy));

    quote.bid.reset();
    quote.ask = kestrel::testing::D("100");
    data->quote_callback(quote);
    settle();
    EXPECT_TRUE(log.Saw("quotes for BTC/USD again; entries allowed"));
    EXPECT_TRUE(runner->RiskGate()->PlaceOrder(buy));
    runner->Stop();
    thread.join();
}

// One side gone while the other still ticks pauses them too. A partial update
// without a side says only that it has not changed.
TEST_F(RunnerSessionTest, AnEmptySideOfTheBookPausesEntries) {
    using kestrel::testing::D;
    LogCapture log;
    std::atomic<std::int64_t> clock_ms{types::ToEpochMillis(Hour(1))};
    options.fill_poll_interval = std::chrono::milliseconds(10);
    options.stale_quote_warning = std::chrono::milliseconds::zero();
    options.risk = trading::RiskLimits{};
    options.risk->max_quote_age = std::chrono::minutes(1);
    std::promise<void> started;
    strategy->on_start = [&started] { started.set_value(); };
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strategy_owner), options,
        [&clock_ms] { return types::FromEpochMillis(clock_ms.load()); });
    std::thread thread([this] { EXPECT_TRUE(runner->Run()); });
    started.get_future().wait();
    types::Quote quote;
    quote.symbol = kSymbol;
    quote.last = D("99.5");
    const auto send = [&](int second, bool ask, bool whole) {
        clock_ms = types::ToEpochMillis(Hour(1) + std::chrono::seconds(second));
        quote.bid = D("99");
        quote.ask = ask ? std::optional(D("100")) : std::nullopt;
        quote.full_book = whole;
        data->quote_callback(quote);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    };
    send(0, true, true);
    for (const int second : {20, 40, 60, 80}) {
        send(second, false, false);
    }
    EXPECT_FALSE(log.Saw("risk gate refuses"));
    for (const int second : {100, 120}) {
        send(second, false, true);
    }
    EXPECT_FALSE(log.Saw("risk gate refuses"));
    send(141, false, true);
    EXPECT_TRUE(log.Saw("no quote with both a bid and an ask for BTC/USD"));
    EXPECT_FALSE(log.Saw("entries allowed"));
    send(142, true, true);
    EXPECT_TRUE(log.Saw("quotes for BTC/USD again; entries allowed"));
    runner->Stop();
    thread.join();
}

// The same for a strategy that takes bars only: its orders still trade at the
// quotes. What it may still place, an exit, waits on the paper venue for the
// next quote instead of filling at the last one.
TEST_F(RunnerSessionTest, StaleQuotesPauseABarStrategyAndHoldItsPaperExits) {
    LogCapture log;
    std::atomic<std::int64_t> clock_ms{types::ToEpochMillis(Hour(1))};
    const auto clock = [&clock_ms] {
        return types::FromEpochMillis(clock_ms.load());
    };
    options.fill_poll_interval = std::chrono::milliseconds(10);
    // For strategies that take quotes: not said of this one as well.
    options.stale_quote_warning = std::chrono::minutes(1);
    options.risk = trading::RiskLimits{};
    options.risk->max_quote_age = std::chrono::minutes(1);
    strategy->quotes = false;
    std::atomic<int> bars_seen{0};
    strategy->on_bar = [&bars_seen] {
        ++bars_seen;
        bars_seen.notify_all();
    };
    std::promise<void> started;
    strategy->on_start = [&started] { started.set_value(); };
    trading::PaperOptions paper_options;
    paper_options.initial_balances = {{"USD", kestrel::testing::D("1000")}};
    auto paper = std::make_shared<trading::PaperTradingVenue>(
        data, paper_options, clock);
    runner = std::make_unique<strategy::Runner>(
        data, paper, std::move(strategy_owner), options, clock);
    types::Result<void> ran;
    std::thread thread([this, &ran] { ran = runner->Run(); });
    started.get_future().wait();
    const auto wait_for = [&log](const char* text) {
        for (int i = 0; i < 500 && !log.Saw(text); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return log.Saw(text);
    };
    const auto quote = [this](const char* bid, const char* ask) {
        types::Quote q;
        q.symbol = kSymbol;
        q.bid = kestrel::testing::D(bid);
        q.ask = kestrel::testing::D(ask);
        data->quote_callback(q);
    };
    const auto send_bar = [this](types::Timestamp open) {
        types::Bar bar;
        bar.open_time = open;
        bar.open = bar.high = bar.low = bar.close = kestrel::testing::D("100");
        data->bar_callback(kSymbol, types::Timeframe::kH1, bar);
    };
    types::OrderRequest order;
    order.symbol = kSymbol;
    order.side = types::Side::kBuy;
    order.type = types::OrderType::kMarket;
    order.quantity = kestrel::testing::D("1");
    quote("99", "100");
    EXPECT_TRUE(runner->RiskGate()->PlaceOrder(order));
    // A bar behind the quote in the queue: once it is handled, so is the
    // quote, and the clock can move on.
    send_bar(Hour(0));
    bars_seen.wait(0);

    clock_ms = types::ToEpochMillis(Hour(1) + std::chrono::seconds(70));
    send_bar(Hour(1));  // wakes the loop, which else checks every 10 s
    EXPECT_TRUE(wait_for("risk gate refuses new positions in it"));
    EXPECT_FALSE(runner->RiskGate()->PlaceOrder(order));
    order.side = types::Side::kSell;
    const auto exit = runner->RiskGate()->PlaceOrder(order);
    quote("90", "91");
    EXPECT_TRUE(wait_for("quotes for BTC/USD again; entries allowed"));
    runner->Stop();
    thread.join();
    ASSERT_OK(ran);
    ASSERT_TRUE(exit);
    EXPECT_TRUE(types::IsActive(exit->state));
    const auto fills = paper->GetFills(types::Timestamp{});
    ASSERT_TRUE(fills);
    ASSERT_EQ(fills->size(), 2u);
    EXPECT_LE((*fills)[1].price, kestrel::testing::D("90"));
    EXPECT_FALSE(log.Saw("the feed may be stale"));
}

// A backtest (Begin and Drain, never Run) replays quotes as far apart as its
// bars: there the last one stands, whatever max_quote_age says.
TEST_F(RunnerSessionTest, ABacktestsQuotesDoNotAge) {
    using kestrel::testing::D;
    options.fill_poll_interval = std::chrono::milliseconds(0);
    options.risk = trading::RiskLimits{};
    options.risk->max_quote_age = std::chrono::minutes(1);
    now = Hour(1);
    const auto clock = [this] { return now; };
    trading::PaperOptions paper_options;
    paper_options.initial_balances = {{"USD", D("1000")}};
    auto paper = std::make_shared<trading::PaperTradingVenue>(
        data, paper_options, clock);
    runner = std::make_unique<strategy::Runner>(
        data, paper, std::move(strategy_owner), options, clock);
    ASSERT_OK(runner->Begin());
    types::Quote quote;
    quote.symbol = kSymbol;
    quote.bid = D("99");
    quote.ask = D("100");
    paper->OnQuote(quote);
    now += std::chrono::minutes(30);
    types::OrderRequest order;
    order.symbol = kSymbol;
    order.side = types::Side::kBuy;
    order.type = types::OrderType::kMarket;
    order.quantity = D("1");
    const auto ack = paper->PlaceOrder(order);
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, types::OrderState::kFilled);
    runner->End();
}

// Buys on the first bar, sells on the second, and buys again once sold.
class ReenteringStrategy : public strategy::Strategy {
   public:
    std::string_view Name() const override { return "reentering"; }
    Requirements Needs() const override {
        Requirements r;
        r.symbols = {kSymbol};
        r.bar_timeframes = {types::Timeframe::kH1};
        return r;
    }
    void OnStart(strategy::Context&) override { started.set_value(); }
    void OnBar(strategy::Context& context, const types::Symbol&,
               types::Timeframe, const types::Bar&) override {
        const bool first = bars == 0;
        EXPECT_TRUE(
            Place(context, first ? types::Side::kBuy : types::Side::kSell));
        ++bars;
        bars.notify_all();
    }
    void OnFill(strategy::Context& context, const types::Fill& fill) override {
        if (fill.side == types::Side::kSell) {
            reentered.set_value(Place(context, types::Side::kBuy));
        }
    }
    static bool Place(strategy::Context& context, types::Side side) {
        types::OrderRequest order;
        order.symbol = kSymbol;
        order.side = side;
        order.type = types::OrderType::kMarket;
        order.quantity = kestrel::testing::D("1");
        return context.Venue().PlaceOrder(order).has_value();
    }

    std::promise<void> started;
    std::promise<bool> reentered;
    std::atomic<int> bars{0};
};

// An exit that waited for quotes fills at the first one, and what the
// strategy does on that fill is not refused for want of quotes.
TEST_F(RunnerSessionTest, AFillAtTheFirstQuoteAfterAGapCanBeFollowedByAnEntry) {
    std::atomic<std::int64_t> clock_ms{types::ToEpochMillis(Hour(1))};
    const auto clock = [&clock_ms] {
        return types::FromEpochMillis(clock_ms.load());
    };
    options.risk = trading::RiskLimits{};
    options.risk->max_quote_age = std::chrono::minutes(1);
    auto owner = std::make_unique<ReenteringStrategy>();
    ReenteringStrategy* reentering = owner.get();
    trading::PaperOptions paper_options;
    paper_options.initial_balances = {{"USD", kestrel::testing::D("1000")}};
    auto paper = std::make_shared<trading::PaperTradingVenue>(
        data, paper_options, clock);
    runner = std::make_unique<strategy::Runner>(data, paper, std::move(owner),
                                                options, clock);
    types::Result<void> ran;
    std::thread thread([this, &ran] { ran = runner->Run(); });
    reentering->started.get_future().wait();
    types::Quote quote;
    quote.symbol = kSymbol;
    quote.bid = kestrel::testing::D("99");
    quote.ask = kestrel::testing::D("100");
    data->quote_callback(quote);
    data->Close(0);
    reentering->bars.wait(0);
    clock_ms = types::ToEpochMillis(Hour(1) + std::chrono::seconds(70));
    data->Close(1);
    reentering->bars.wait(1);
    auto reentered = reentering->reentered.get_future();
    EXPECT_EQ(reentered.wait_for(std::chrono::milliseconds(0)),
              std::future_status::timeout);
    data->quote_callback(quote);
    const bool heard = reentered.wait_for(std::chrono::seconds(5)) ==
                       std::future_status::ready;
    runner->Stop();
    thread.join();
    ASSERT_OK(ran);
    ASSERT_TRUE(heard);
    EXPECT_TRUE(reentered.get());
}

// A bar's close is the current price only until the next bar closes or a
// later quote comes.
TEST_F(RunnerSessionTest, ALateBarsCloseIsNotTheCurrentPrice) {
    using kestrel::testing::D;
    options.risk = trading::RiskLimits{};
    options.risk->max_loss_per_position = D("10");
    options.risk->watch_interval = std::chrono::milliseconds(0);
    venue->positions = {types::Position{kSymbol, D("1"), D("100"), {}}};
    strategy->quotes = false;
    Build();
    now = Hour(1);
    ASSERT_OK(runner->Begin());
    const auto send = [this](int hour) {
        types::Bar bar;
        bar.open_time = Hour(hour);
        bar.open = bar.high = bar.low = bar.close = D("80");  // down 20
        data->bar_callback(kSymbol, types::Timeframe::kH1, bar);
        runner->Drain();
    };
    // The gate's closes; the strategy buys at the open.
    const auto closes = [this] {
        return std::ranges::count_if(venue->orders, [](const auto& order) {
            return order.side == types::Side::kSell;
        });
    };
    now = Hour(3);  // the bar of hour 2 has closed too
    send(1);
    EXPECT_EQ(closes(), 0);

    now = Hour(3) + std::chrono::seconds(5);
    types::Quote quote;
    quote.symbol = kSymbol;
    quote.last = D("100");
    data->quote_callback(quote);
    now += std::chrono::seconds(5);
    send(2);
    EXPECT_EQ(closes(), 0);

    now = Hour(4);
    send(3);
    EXPECT_EQ(closes(), 1);
    runner->End();
}

TEST_F(RunnerSessionTest, ASessionSleptThroughGetsNoHooks) {
    Build();
    ASSERT_OK(runner->Begin());
    now = Hour(27);  // the next day's session, mid-way
    runner->Drain();
    // Day 0 is over without hooks; day 1's open is called on reaching it.
    EXPECT_EQ(strategy->hooks, (std::vector<std::string>{"start", "open"}));
    EXPECT_EQ(strategy->times, std::vector<types::Timestamp>{Hour(27)});
    runner->End();
}

TEST_F(RunnerSessionTest, AMarketThatNeverClosesHasNoSessions) {
    data->hours = types::MarketHours::AlwaysOpen();
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(strategy->open_at_start);
    EXPECT_FALSE(strategy->session_at_start);
    EXPECT_TRUE(strategy->order_at_start.has_value());
    EXPECT_FALSE(runner->NextSessionEvent());
    runner->End();
}

TEST_F(RunnerSessionTest, TheRiskGateClosesOnADrawdownOnlyOnceTheMarketOpens) {
    options.risk = trading::RiskLimits{};
    options.risk->max_drawdown_close = kestrel::testing::D("10");
    venue->positions = {types::Position{
        kSymbol, kestrel::testing::D("1"), kestrel::testing::D("100"), {}}};
    Build();
    ASSERT_OK(runner->Begin());
    const int cancels_at_start = venue->cancel_all_calls;
    now = Hour(0) + std::chrono::seconds(1);
    types::Quote quote;
    quote.symbol = kSymbol;
    quote.last = kestrel::testing::D("4");  // down 96 while the market is shut
    data->quote_callback(quote);
    runner->Drain();
    EXPECT_EQ(venue->cancel_all_calls, cancels_at_start + 1);  // halted
    EXPECT_TRUE(venue->orders.empty());

    // The gate hears of the open before the strategy does, with no new quote.
    EXPECT_EQ(Advance(), Hour(1));
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, types::Side::kSell);
    EXPECT_EQ(venue->orders[0].type, types::OrderType::kMarket);
    EXPECT_EQ(venue->orders[0].quantity, kestrel::testing::D("1"));
    EXPECT_FALSE(strategy->order_at_open.has_value());  // halted
    runner->End();
}

TEST_F(RunnerSessionTest, TheRiskGateClosesAPositionOnlyAtAnOpenMarketPrice) {
    options.risk = trading::RiskLimits{};
    options.risk->max_loss_per_position = kestrel::testing::D("10");
    venue->positions = {types::Position{
        kSymbol, kestrel::testing::D("1"), kestrel::testing::D("100"), {}}};
    Build();
    ASSERT_OK(runner->Begin());
    now = Hour(0) + std::chrono::seconds(1);
    types::Quote quote;
    quote.symbol = kSymbol;
    quote.last = kestrel::testing::D("4");  // down 96 while the market is shut
    data->quote_callback(quote);
    runner->Drain();
    EXPECT_TRUE(venue->orders.empty());

    EXPECT_EQ(Advance(), Hour(1));
    EXPECT_TRUE(venue->orders.empty());
    EXPECT_FALSE(strategy->order_at_open.has_value());  // paused for the day

    now += std::chrono::seconds(1);
    data->quote_callback(quote);  // still down 96 with the market open
    runner->Drain();
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, types::Side::kSell);
    EXPECT_EQ(venue->orders[0].type, types::OrderType::kMarket);
    EXPECT_EQ(venue->orders[0].quantity, kestrel::testing::D("1"));
    runner->End();
}

TEST_F(RunnerSessionTest, ABarStrategysGateHearsTheRunnersQuotesOnlyInHours) {
    strategy->quotes = false;
    options.risk = trading::RiskLimits{};
    options.risk->max_drawdown_close = kestrel::testing::D("10");
    venue->positions = {types::Position{
        kSymbol, kestrel::testing::D("1"), kestrel::testing::D("100"), {}}};
    Build();
    ASSERT_OK(runner->Begin());
    const int cancels_at_start = venue->cancel_all_calls;
    now = Hour(0) + std::chrono::seconds(1);
    types::Quote quote;
    quote.symbol = kSymbol;
    quote.last = kestrel::testing::D("4");  // down 96 while the market is shut
    data->quote_callback(quote);
    runner->Drain();
    EXPECT_EQ(venue->cancel_all_calls, cancels_at_start);  // not heard

    EXPECT_EQ(Advance(), Hour(1));
    EXPECT_TRUE(strategy->order_at_open.has_value());  // not halted
    now += std::chrono::seconds(1);
    data->quote_callback(quote);  // still down 96 with the market open
    runner->Drain();
    EXPECT_EQ(venue->cancel_all_calls, cancels_at_start + 1);  // halted
    ASSERT_FALSE(venue->orders.empty());
    EXPECT_EQ(venue->orders.back().side, types::Side::kSell);
    EXPECT_EQ(venue->orders.back().type, types::OrderType::kMarket);
    runner->End();
}

TEST(LogContextTest, BuildsPrefixUpdatesInPlaceAndRemovesEmptyFields) {
    const strategy::LogContext empty;
    EXPECT_TRUE(empty.Strategy().empty());
    EXPECT_TRUE(empty.Fields().empty());
    EXPECT_TRUE(empty.Prefix().empty());

    const auto base = empty.WithStrategy("market_maker")
                          .With("symbol", "ZEC/USDT")
                          .With("mode", "paper");
    EXPECT_EQ(base.Strategy(), "market_maker");
    EXPECT_TRUE(base.Has("symbol"));
    EXPECT_TRUE(base.Has("mode"));
    EXPECT_FALSE(base.Has("run"));
    EXPECT_EQ(base.Prefix(), "market_maker symbol=ZEC/USDT mode=paper");

    // Updating an existing key keeps its position; the original is unchanged.
    const auto updated = base.With("symbol", "BTC/USDT");
    EXPECT_EQ(base.Prefix(), "market_maker symbol=ZEC/USDT mode=paper");
    EXPECT_EQ(updated.Prefix(), "market_maker symbol=BTC/USDT mode=paper");
    ASSERT_EQ(updated.Fields().size(), 2u);
    EXPECT_EQ(updated.Fields()[0],
              (strategy::LogContext::Field{"symbol", "BTC/USDT"}));
    EXPECT_EQ(updated.Fields()[1],
              (strategy::LogContext::Field{"mode", "paper"}));

    // An empty value removes the field; an empty strategy name leaves the
    // fields alone.
    const auto trimmed = updated.With("mode", "");
    EXPECT_FALSE(trimmed.Has("mode"));
    EXPECT_EQ(trimmed.Prefix(), "market_maker symbol=BTC/USDT");
    EXPECT_EQ(trimmed.WithStrategy("").Prefix(), "symbol=BTC/USDT");
}

TEST(LogContextTest, WithDefaultKeepsASetValue) {
    const auto base = strategy::LogContext("breakout").With("symbol", "F");
    EXPECT_EQ(base.WithDefault("symbol", "SCHB").Prefix(), "breakout symbol=F");
    EXPECT_EQ(base.WithDefault("run", "7").Prefix(), "breakout symbol=F run=7");
}

TEST(LogContextTest, QuotesValuesThatWouldBeAmbiguous) {
    const strategy::LogContext base("market_maker");
    EXPECT_EQ(base.With("note", "two words").Prefix(),
              R"(market_maker note="two words")");
    EXPECT_EQ(base.With("expr", "a=b").Prefix(), R"(market_maker expr="a=b")");
    EXPECT_EQ(base.With("q", R"(say "hi" \ bye)").Prefix(),
              R"(market_maker q="say \"hi\" \\ bye")");
    EXPECT_EQ(base.With("symbol", "BRK.B").Prefix(),
              "market_maker symbol=BRK.B");
    EXPECT_EQ(base.With("note", "a\nb\tc\x01").Prefix(),
              R"(market_maker note="a\nb\tc\x01")");

    // Later fields follow a quoted one as usual; the stored value is raw.
    const auto two = base.With("note", "two words").With("run", "7");
    EXPECT_EQ(two.Prefix(), R"(market_maker note="two words" run=7)");
    EXPECT_EQ(two.Fields()[0].value, "two words");
    EXPECT_EQ(two.With("note", "one").Prefix(), "market_maker note=one run=7");
}

TEST(LogContextTest, RoutesMessagesToCustomSinkAndSpdlog) {
    using Level = strategy::LogContext::Level;
    std::vector<std::pair<Level, std::string>> captured;
    const auto sink = [&](Level level, std::string_view line) {
        captured.emplace_back(level, std::string(line));
    };

    const auto ctx =
        strategy::LogContext("breakout", sink).With("symbol", "NVDA");
    ctx.Debug("setup {} bars", 4);
    ctx.Info("armed at {}", 120);
    ctx.Warn("slippage {} bps", 5);
    ctx.Error("cancel failed");

    ASSERT_EQ(captured.size(), 4u);
    EXPECT_EQ(captured[0],
              std::pair(Level::kDebug,
                        std::string("breakout symbol=NVDA: setup 4 bars")));
    EXPECT_EQ(captured[1],
              std::pair(Level::kInfo,
                        std::string("breakout symbol=NVDA: armed at 120")));
    EXPECT_EQ(captured[2],
              std::pair(Level::kWarn,
                        std::string("breakout symbol=NVDA: slippage 5 bps")));
    EXPECT_EQ(captured[3],
              std::pair(Level::kError,
                        std::string("breakout symbol=NVDA: cancel failed")));

    // Without a prefix, no leading ": " is added.
    captured.clear();
    strategy::LogContext("", sink).Info("plain {}", 1);
    ASSERT_EQ(captured.size(), 1u);
    EXPECT_EQ(captured[0].second, "plain 1");

    // Without a custom sink, messages go to spdlog with the prefix.
    LogCapture spd;
    strategy::LogContext("ma_crossover")
        .With("symbol", "ETH/USD")
        .Info("buy {} ETH/USD", 2);
    EXPECT_TRUE(spd.Saw("ma_crossover symbol=ETH/USD: buy 2 ETH/USD"));
}

TEST_F(RunnerTest, PopulatesPerStrategyLogContextAndExposesItToHooks) {
    std::vector<std::string> lines;
    options.log = strategy::LogContext("", [&](strategy::LogContext::Level,
                                               std::string_view line) {
                      lines.emplace_back(line);
                  }).With("run", "7");
    strategy->on_timer = [this] {
        // Trigger a hook log and a runner error log in the same run.
    };
    strategy->throw_on_bar = true;
    Build();
    // Before Begin(), the strategy name is set from Strategy::Name().
    EXPECT_EQ(runner->Log().Strategy(), "recording");
    EXPECT_EQ(runner->Log().Prefix(), "recording run=7");

    ASSERT_OK(runner->Begin());
    // Begin() adds symbol=<symbol> for a single-symbol strategy.
    EXPECT_EQ(runner->Log().Prefix(), "recording run=7 symbol=BTC/USD");

    data->Close(5);  // throws "boom", logged as the strategy is faulted
    EXPECT_TRUE(runner->Drain());
    runner->End();

    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0], "recording run=7 symbol=BTC/USD: OnBar threw: boom");
}

TEST_F(RunnerTest, MultiSymbolStrategyLogContextOmitsSingleSymbolField) {
    strategy->requirements.symbols = {"BTC/USD", "ETH/USD"};
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_EQ(runner->Log().Prefix(), "recording");
    EXPECT_FALSE(runner->Log().Has("symbol"));
    runner->End();
}

TEST_F(RunnerTest, TrackOrderDeliversUpdatesForAdoptedOrders) {
    types::OrderStatus adopted;
    adopted.order_id = "adopted-stop";
    adopted.symbol = kSymbol;
    adopted.side = types::Side::kSell;
    adopted.type = types::OrderType::kStop;
    adopted.quantity = types::Decimal::FromInt(1);
    adopted.state = types::OrderState::kNew;
    strategy->track_on_start = adopted;
    venue->open_orders = {adopted};

    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strategy->updates.empty());

    // Partial fill while open reaches OnOrderUpdate.
    venue->open_orders[0].state = types::OrderState::kPartiallyFilled;
    venue->open_orders[0].filled_quantity = types::Decimal(4, 1);
    EXPECT_TRUE(runner->Drain());
    ASSERT_EQ(strategy->updates.size(), 1u);
    EXPECT_EQ(std::get<0>(strategy->updates[0]), "adopted-stop");
    EXPECT_EQ(std::get<1>(strategy->updates[0]),
              types::OrderState::kPartiallyFilled);

    // Leaving open_orders triggers GetOrder and delivers the final closed state
    // once.
    venue->open_orders.clear();
    adopted.state = types::OrderState::kCancelled;
    adopted.filled_quantity = types::Decimal(4, 1);
    venue->order_states["adopted-stop"] = adopted;
    EXPECT_TRUE(runner->Drain());
    ASSERT_EQ(strategy->updates.size(), 2u);
    EXPECT_EQ(std::get<1>(strategy->updates[1]), types::OrderState::kCancelled);
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->updates.size(), 2u);
    runner->End();
}

TEST_F(RunnerTest, DrainNeverInvokesLoopCallback) {
    std::atomic<int> turns{0};
    options.max_idle_sleep = std::chrono::milliseconds(5);
    options.on_loop_turn = [&turns] {
        turns.fetch_add(1, std::memory_order_relaxed);
    };
    Build();
    ASSERT_OK(runner->Begin());
    data->Close(5);
    EXPECT_TRUE(runner->Drain());
    runner->End();
    EXPECT_EQ(turns.load(), 0);
}

TEST_F(RunnerTest, RunStampsLoopCallbackWhileIdleOn24x7Market) {
    std::atomic<int> turns{0};
    options.fill_poll_interval = std::chrono::milliseconds::zero();
    options.fill_backstop_interval = std::chrono::milliseconds::zero();
    options.quote_stream_down = std::chrono::milliseconds::zero();
    options.stale_quote_warning = std::chrono::milliseconds::zero();
    options.late_bar_error = std::chrono::milliseconds::zero();
    Build();
    runner->SetLoopCallback(
        [&turns] { turns.fetch_add(1, std::memory_order_relaxed); },
        std::chrono::milliseconds(5));

    auto started = strategy->started.get_future();
    thread = std::thread([this] { result = runner->Run(); });
    started.wait();
    for (int i = 0; i < 500 && turns.load() < 4; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    Finish();
    EXPECT_GE(turns.load(), 4);
}

TEST_F(RunnerTest, ValuesThirdAssetFeeUsingDataSourceBarsForGateAndRecorder) {
    auto trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = trade_log;
    options.pnl_interval = std::chrono::seconds(60);
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = kestrel::testing::D("10");

    types::Bar bnb_bar;
    bnb_bar.open_time = Hour(5) - std::chrono::minutes(1);
    bnb_bar.open = bnb_bar.high = bnb_bar.low = bnb_bar.close =
        kestrel::testing::D("600");
    data->bars_by_symbol[{"BNB/USD", Timeframe::kM1}] = {bnb_bar};
    data->bars_by_symbol[{kSymbol, Timeframe::kH1}] = data->history;

    Build();
    ASSERT_OK(runner->Begin());

    // 0.02 BNB fee @ 600 USD/BNB = 12 USD realized loss, tripping the 10 USD
    // daily loss gate and recording -12 in the P&L snapshot.
    types::Fill fill;
    fill.fill_id = "bnb-fee-1";
    fill.order_id = "ord-1";
    fill.symbol = kSymbol;
    fill.side = types::Side::kBuy;
    fill.quantity = kestrel::testing::D("1");
    fill.price = kestrel::testing::D("100");
    fill.fee = kestrel::testing::D("0.02");
    fill.fee_asset = "BNB";
    fill.time = Hour(5) + std::chrono::seconds(5);
    venue->fills = {fill};

    types::Position pos;
    pos.symbol = kSymbol;
    pos.quantity = kestrel::testing::D("1");
    pos.average_price = kestrel::testing::D("100");
    venue->positions = {pos};

    EXPECT_TRUE(runner->Drain());

    types::OrderRequest entry;
    entry.symbol = kSymbol;
    entry.side = types::Side::kBuy;
    entry.type = types::OrderType::kMarket;
    entry.quantity = kestrel::testing::D("0.5");
    auto rejected = runner->RiskGate()->PlaceOrder(entry);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().category, ErrorCategory::kRejected);

    runner->End();
    ASSERT_FALSE(trade_log->snapshots.empty());
    ASSERT_EQ(trade_log->snapshots.back().second.size(), 1u);
    EXPECT_EQ(trade_log->snapshots.back().second[0].symbol, kSymbol);
    EXPECT_EQ(trade_log->snapshots.back().second[0].realized,
              kestrel::testing::D("-12"));
}

TEST_F(RunnerTest,
       UnpricedThirdAssetFeeSkipsBareTickerAndHourlyFallbackOnNotFound) {
    auto trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = trade_log;
    options.pnl_interval = std::chrono::seconds(60);
    options.risk = trading::RiskLimits{};
    options.risk->max_daily_loss = kestrel::testing::D("10");

    data->bars_by_symbol[{kSymbol, Timeframe::kH1}] = data->history;
    data->not_found_bar_symbols = {"SHIB/USD", "USD/SHIB"};

    std::vector<std::string> notices;
    struct ScopedNotice {
        explicit ScopedNotice(std::vector<std::string>& out) {
            util::SetNoticeHandler(
                [&out](std::string_view text) { out.emplace_back(text); });
        }
        ~ScopedNotice() { util::SetNoticeHandler({}); }
    } capture_notices(notices);

    Build();
    ASSERT_OK(runner->Begin());
    data->get_bars_calls.clear();

    types::Fill fill;
    fill.fill_id = "shib-fee-1";
    fill.order_id = "ord-1";
    fill.symbol = kSymbol;  // "BTC/USD"
    fill.side = types::Side::kBuy;
    fill.quantity = kestrel::testing::D("1");
    fill.price = kestrel::testing::D("100");
    fill.fee = kestrel::testing::D("500");
    fill.fee_asset = "SHIB";
    fill.time = Hour(5) + std::chrono::seconds(5);
    venue->fills = {fill};

    types::Position pos;
    pos.symbol = kSymbol;
    pos.quantity = kestrel::testing::D("1");
    pos.average_price = kestrel::testing::D("100");
    venue->positions = {pos};

    EXPECT_TRUE(runner->Drain());
    // Also exercise RiskGate's CatchUpFills on the same fill: the shared
    // UnpricedFeeNotices ensures only one Notice goes out across recorder and
    // gate.
    types::OrderRequest entry;
    entry.symbol = kSymbol;
    entry.side = types::Side::kBuy;
    entry.type = types::OrderType::kMarket;
    entry.quantity = kestrel::testing::D("0.5");
    ASSERT_OK(runner->RiskGate()->PlaceOrder(entry));
    runner->End();

    // Only 1m SHIB/USD and 1m USD/SHIB are queried once (shared across gate
    // and recorder): no bare "SHIB" probe, no 1h fallback on kNotFound, and
    // exactly one util::Notice emitted.
    const std::vector<std::pair<types::Symbol, Timeframe>> expected = {
        {"SHIB/USD", Timeframe::kM1},
        {"USD/SHIB", Timeframe::kM1},
    };
    EXPECT_EQ(data->get_bars_calls, expected);
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_NE(notices[0].find("SHIB/USD"), std::string::npos);
    EXPECT_NE(notices[0].find(kSymbol), std::string::npos);
}

TEST_F(RunnerTest, DropsImpossibleFillsAndLogsErrorOnTrackedOrderOverfill) {
    using Level = strategy::LogContext::Level;
    std::vector<std::string> errors;
    options.log = strategy::LogContext(
        "", [&](Level level, std::string_view line) {
            if (level == Level::kError) {
                errors.emplace_back(line);
            }
        });
    strategy->orders_on_start = 1;  // places order-1 for quantity 1

    auto zero_price = FillAt("bad-zero-price", 6);
    zero_price.price = types::Decimal();
    auto neg_price = FillAt("bad-neg-price", 6);
    neg_price.price = kestrel::testing::D("-10");
    auto neg_qty = FillAt("bad-neg-qty", 6);
    neg_qty.quantity = kestrel::testing::D("-0.5");
    auto neg_fee = FillAt("bad-neg-fee", 6);
    neg_fee.fee = kestrel::testing::D("-0.01");

    auto part1 = FillAt("ok-1", 6);
    part1.order_id = "order-1";
    part1.quantity = kestrel::testing::D("0.6");
    auto part2 = FillAt("ok-2", 6);
    part2.order_id = "order-1";
    part2.quantity = kestrel::testing::D("0.7");  // 0.6 + 0.7 = 1.3 > 1.0!

    venue->fills = {zero_price, neg_price, neg_qty, neg_fee, part1, part2};
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    runner->End();

    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"ok-1", "ok-2"}));
    ASSERT_EQ(errors.size(), 5u);  // 4 impossible fills + 1 overfill
    EXPECT_NE(errors.back().find("overfilled"), std::string::npos);
}

TEST_F(RunnerTest, OverdueFilledOrderWarnsOnceAndQueriesGetOrder) {
    using Level = strategy::LogContext::Level;
    // 1. Missing on GetOrder (kNotFound): warns once, logs error, stops asking.
    {
        std::vector<std::pair<Level, std::string>> logs;
        options = strategy::RunnerOptions{};
        options.overdue_fill_polls = 2;
        options.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });
        venue = std::make_shared<RecordingVenue>();
        venue->ack_state = types::OrderState::kFilled;
        strategy_owner = std::make_unique<RecordingStrategy>();
        strategy = strategy_owner.get();
        strategy->requirements.symbols = {kSymbol};
        strategy->requirements.bar_timeframes = {Timeframe::kH1};
        strategy->orders_on_start = 1;

        Build();
        ASSERT_OK(runner->Begin());
        EXPECT_TRUE(runner->Drain());  // poll 1: below threshold
        EXPECT_EQ(venue->get_order_calls, 0);
        EXPECT_TRUE(runner->Drain());  // poll 2: warns + GetOrder -> kNotFound
        EXPECT_EQ(venue->get_order_calls, 1);
        ASSERT_EQ(strategy->updates.size(), 1u);
        EXPECT_EQ(strategy->updates[0],
                  Update("order-1", types::OrderState::kExpired,
                         types::Decimal::FromInt(0)));
        EXPECT_TRUE(runner->Drain());  // poll 3: resolved, not asked again
        EXPECT_EQ(venue->get_order_calls, 1);
        EXPECT_EQ(strategy->updates.size(), 1u);
        runner->End();

        const auto count = [&](Level lvl, std::string_view needle) {
            return std::ranges::count_if(logs, [&](const auto& e) {
                return e.first == lvl &&
                       e.second.find(needle) != std::string::npos;
            });
        };
        EXPECT_EQ(count(Level::kWarn, "acknowledged as filled"), 1);
        EXPECT_EQ(count(Level::kError, "not found"), 1);
    }

    // 2. Venue reports order was actually cancelled, not filled: logs error and
    // delivers OnOrderUpdate(kCancelled) so the strategy unsticks.
    {
        std::vector<std::pair<Level, std::string>> logs;
        options = strategy::RunnerOptions{};
        options.overdue_fill_polls = 2;
        options.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });
        venue = std::make_shared<RecordingVenue>();
        venue->ack_state = types::OrderState::kFilled;
        types::OrderStatus cancelled;
        cancelled.order_id = "order-1";
        cancelled.symbol = kSymbol;
        cancelled.state = types::OrderState::kCancelled;
        cancelled.quantity = types::Decimal::FromInt(1);
        venue->order_states["order-1"] = cancelled;

        strategy_owner = std::make_unique<RecordingStrategy>();
        strategy = strategy_owner.get();
        strategy->requirements.symbols = {kSymbol};
        strategy->requirements.bar_timeframes = {Timeframe::kH1};
        strategy->orders_on_start = 1;

        Build();
        ASSERT_OK(runner->Begin());
        EXPECT_TRUE(runner->Drain());
        EXPECT_TRUE(runner->Drain());
        runner->End();

        ASSERT_EQ(strategy->updates.size(), 1u);
        EXPECT_EQ(std::get<0>(strategy->updates[0]), "order-1");
        EXPECT_EQ(std::get<1>(strategy->updates[0]),
                  types::OrderState::kCancelled);
        const bool logged_err = std::ranges::any_of(logs, [](const auto& e) {
            return e.first == Level::kError &&
                   e.second.find("now reports cancelled") != std::string::npos;
        });
        EXPECT_TRUE(logged_err);
    }

    // 3. Venue confirms kFilled while GetFills still has nothing: its fill
    // is late, not lost. Logs an error once, ends nothing (a strategy told it
    // ended would get the late fill for an order it gave up on), stops
    // looking it up, and the fill finishes it when it arrives.
    {
        std::vector<std::pair<Level, std::string>> logs;
        options = strategy::RunnerOptions{};
        options.overdue_fill_polls = 1;
        options.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });
        venue = std::make_shared<RecordingVenue>();
        venue->ack_state = types::OrderState::kFilled;
        types::OrderStatus confirmed;
        confirmed.order_id = "order-1";
        confirmed.symbol = kSymbol;
        confirmed.state = types::OrderState::kFilled;
        confirmed.quantity = types::Decimal::FromInt(1);
        confirmed.filled_quantity = types::Decimal::FromInt(1);
        venue->order_states["order-1"] = confirmed;

        strategy_owner = std::make_unique<RecordingStrategy>();
        strategy = strategy_owner.get();
        strategy->requirements.symbols = {kSymbol};
        strategy->requirements.bar_timeframes = {Timeframe::kH1};
        strategy->orders_on_start = 1;

        Build();
        ASSERT_OK(runner->Begin());
        EXPECT_TRUE(runner->Drain());
        EXPECT_TRUE(strategy->updates.empty());
        EXPECT_EQ(venue->get_order_calls, 1);
        EXPECT_TRUE(runner->Drain());
        EXPECT_TRUE(runner->Drain());
        EXPECT_TRUE(strategy->updates.empty());
        EXPECT_EQ(venue->get_order_calls, 1);  // not looked up again

        types::Fill late = FillAt("f-late", 5);
        late.order_id = "order-1";
        venue->fills = {late};
        EXPECT_TRUE(runner->Drain());
        EXPECT_EQ(strategy->fills, std::vector<std::string>{"f-late"});
        EXPECT_TRUE(strategy->updates.empty());
        runner->End();

        const auto errors = std::ranges::count_if(logs, [](const auto& e) {
            return e.first == Level::kError &&
                   e.second.find("confirmed filled on the venue") !=
                       std::string::npos;
        });
        EXPECT_EQ(errors, 1);
    }

    // 4. Venue acks kFilled, no fill arrives, and GetOrder reveals the order
    // is still resting at kNew with 0 filled -> logs Error, delivers
    // OnOrderUpdate(kNew) immediately, and keeps tracking future updates.
    {
        std::vector<std::pair<Level, std::string>> logs;
        options = strategy::RunnerOptions{};
        options.overdue_fill_polls = 1;
        options.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });

        venue = std::make_shared<RecordingVenue>();
        venue->ack_state = types::OrderState::kFilled;
        types::OrderStatus resting;
        resting.order_id = "order-1";
        resting.symbol = kSymbol;
        resting.quantity = types::Decimal::FromInt(1);
        resting.filled_quantity = types::Decimal();
        resting.state = types::OrderState::kNew;
        venue->order_states["order-1"] = resting;

        strategy_owner = std::make_unique<RecordingStrategy>();
        strategy = strategy_owner.get();
        strategy->requirements.symbols = {kSymbol};
        strategy->requirements.bar_timeframes = {Timeframe::kH1};
        strategy->orders_on_start = 1;

        Build();
        ASSERT_OK(runner->Begin());
        EXPECT_TRUE(runner->Drain());
        ASSERT_EQ(strategy->updates.size(), 1u);
        EXPECT_EQ(std::get<1>(strategy->updates[0]), types::OrderState::kNew);

        resting.state = types::OrderState::kCancelled;
        venue->order_states["order-1"] = resting;
        EXPECT_TRUE(runner->Drain());
        ASSERT_EQ(strategy->updates.size(), 2u);
        EXPECT_EQ(std::get<1>(strategy->updates[1]),
                  types::OrderState::kCancelled);
        runner->End();
    }
}

TEST_F(RunnerTest,
       HoldingsReconciliationHandlesUnadoptedCoinsTwoStrikesAndSkipsDrain) {
    using Level = strategy::LogContext::Level;
    kestrel::testing::Notices notices;

    // 1. MomentumRotation with adopt_holdings = false and 5 pre-existing BTC:
    // unadopted 5 BTC does NOT false-positive; external drop to 2 BTC warns on
    // strike 1, emits Error + Notice on strike 2, and logs Info on recovery.
    {
        std::vector<std::pair<Level, std::string>> logs;
        types::Timestamp sim_now = Hour(5);

        strategy::MomentumRotationParams params;
        params.symbols = {kSymbol, "ETH/USD"};
        params.timeframe = Timeframe::kH1;
        params.lookback_bars = 2;
        params.rebalance_bars = 10;
        params.top_n = 1;
        params.adopt_holdings = false;
        auto mr = std::make_unique<strategy::MomentumRotation>(params);

        auto v = std::make_shared<RecordingVenue>();
        v->balances = {
            {"BTC", kestrel::testing::D("5"), kestrel::testing::D("5"), {}},
            {"USD", kestrel::testing::D("1000"), kestrel::testing::D("1000"),
             {}},
        };

        strategy::RunnerOptions opts;
        opts.fill_poll_interval = std::chrono::milliseconds::zero();
        opts.fill_backstop_interval = std::chrono::milliseconds::zero();
        opts.quote_stream_down = std::chrono::milliseconds::zero();
        opts.stale_quote_warning = std::chrono::milliseconds::zero();
        opts.late_bar_error = std::chrono::milliseconds::zero();
        opts.holdings_check_interval = std::chrono::minutes(5);
        opts.max_idle_sleep = std::chrono::milliseconds(1);
        opts.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });

        std::unique_ptr<strategy::Runner> r;
        int step = 0;
        opts.on_loop_turn = [&] {
            ++step;
            if (step == 1) {
                // Advance 5 min with 5 BTC still on account -> 0 warnings!
                sim_now += std::chrono::minutes(5);
            } else if (step == 2) {
                // External withdrawal drops BTC to 2 -> next turn is strike 1.
                v->balances[0].total = v->balances[0].available =
                    kestrel::testing::D("2");
                sim_now += std::chrono::minutes(5);
            } else if (step == 3) {
                // Still 2 BTC -> next turn is strike 2 (Error + Notice).
                sim_now += std::chrono::minutes(5);
            } else if (step == 4) {
                // Restored to 5 BTC -> next turn logs recovery Info.
                v->balances[0].total = v->balances[0].available =
                    kestrel::testing::D("5");
                sim_now += std::chrono::minutes(5);
            } else if (step >= 5) {
                r->Stop();
            }
        };

        r = std::make_unique<strategy::Runner>(
            data, v, std::move(mr), opts, [&sim_now] { return sim_now; });
        ASSERT_OK(r->Run());

        const auto count = [&](Level lvl, std::string_view needle) {
            return std::ranges::count_if(logs, [&](const auto& e) {
                return e.first == lvl &&
                       e.second.find(needle) != std::string::npos;
            });
        };
        EXPECT_EQ(count(Level::kWarn, "holdings mismatch on BTC"), 1);
        EXPECT_EQ(count(Level::kError, "holdings mismatch persisted on BTC"),
                  1);
        EXPECT_EQ(notices.Count("holdings mismatch persisted on BTC"), 1u);
        EXPECT_EQ(count(Level::kInfo, "holdings for BTC match the account"), 1);
    }

    // 1b. MomentumRotation with adopt_holdings = true adopts the 5 BTC (0
    // unadopted), stays quiet at 5 BTC, and warns + alerts when BTC drops.
    {
        std::vector<std::pair<Level, std::string>> logs;
        types::Timestamp sim_now = Hour(5);

        strategy::MomentumRotationParams params;
        params.symbols = {kSymbol, "ETH/USD"};
        params.timeframe = Timeframe::kH1;
        params.lookback_bars = 2;
        params.rebalance_bars = 10;
        params.top_n = 1;
        params.adopt_holdings = true;
        auto mr = std::make_unique<strategy::MomentumRotation>(params);

        auto v = std::make_shared<RecordingVenue>();
        v->balances = {
            {"BTC", kestrel::testing::D("5"), kestrel::testing::D("5"), {}},
            {"USD", kestrel::testing::D("1000"), kestrel::testing::D("1000"),
             {}},
        };

        strategy::RunnerOptions opts;
        opts.fill_poll_interval = std::chrono::milliseconds::zero();
        opts.fill_backstop_interval = std::chrono::milliseconds::zero();
        opts.quote_stream_down = std::chrono::milliseconds::zero();
        opts.stale_quote_warning = std::chrono::milliseconds::zero();
        opts.late_bar_error = std::chrono::milliseconds::zero();
        opts.holdings_check_interval = std::chrono::minutes(5);
        opts.max_idle_sleep = std::chrono::milliseconds(1);
        opts.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });

        std::unique_ptr<strategy::Runner> r;
        int step = 0;
        opts.on_loop_turn = [&] {
            ++step;
            if (step == 1) {
                sim_now += std::chrono::minutes(5);
            } else if (step == 2) {
                v->balances[0].total = v->balances[0].available =
                    kestrel::testing::D("1");
                sim_now += std::chrono::minutes(5);
            } else if (step == 3) {
                sim_now += std::chrono::minutes(5);
            } else if (step >= 4) {
                r->Stop();
            }
        };

        r = std::make_unique<strategy::Runner>(
            data, v, std::move(mr), opts, [&sim_now] { return sim_now; });
        ASSERT_OK(r->Run());

        const auto count = [&](Level lvl, std::string_view needle) {
            return std::ranges::count_if(logs, [&](const auto& e) {
                return e.first == lvl &&
                       e.second.find(needle) != std::string::npos;
            });
        };
        EXPECT_EQ(count(Level::kWarn, "unadopted 0"), 1);
        EXPECT_EQ(count(Level::kError, "holdings mismatch persisted on BTC"),
                  1);
    }

    // 2. Drain() never runs CheckHoldings even with a short interval and
    // altered balances.
    {
        std::vector<std::pair<Level, std::string>> logs;
        options = strategy::RunnerOptions{};
        options.holdings_check_interval = std::chrono::milliseconds(1);
        options.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });
        venue = std::make_shared<RecordingVenue>();
        venue->balances = {
            {"BTC", kestrel::testing::D("99"), kestrel::testing::D("99"), {}}};
        types::Timestamp sim_now = Hour(5);
        strategy_owner = std::make_unique<RecordingStrategy>();
        strategy = strategy_owner.get();
        strategy->requirements.symbols = {kSymbol};
        strategy->requirements.bar_timeframes = {Timeframe::kH1};
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(strategy_owner), options,
            [&sim_now] { return sim_now; });
        ASSERT_OK(runner->Begin());
        sim_now += std::chrono::minutes(10);
        data->Close(5);
        EXPECT_TRUE(runner->Drain());
        runner->End();

        const bool any_holdings_log =
            std::ranges::any_of(logs, [](const auto& e) {
                return e.second.find("holdings mismatch") != std::string::npos;
            });
        EXPECT_FALSE(any_holdings_log);
    }
}

TEST_F(RunnerTest,
       SharedAccountVenueFiltersForeignFillsAndRetriesTransientGetOrder) {
    using Level = strategy::LogContext::Level;
    std::vector<std::pair<Level, std::string>> logs;
    options.log = strategy::LogContext(
        "", [&](Level level, std::string_view line) {
            logs.emplace_back(level, std::string(line));
        });

    venue->shared_account_fills = true;
    venue->client_id_prefix = "kst-run77-";
    strategy->orders_on_start = 1;  // places "order-1"

    types::OrderStatus adopted;
    adopted.order_id = "adopted-2";
    adopted.symbol = kSymbol;
    adopted.quantity = types::Decimal::FromInt(1);
    adopted.state = types::OrderState::kNew;
    strategy->track_on_start = adopted;
    venue->open_orders = {adopted};

    types::OrderStatus other_run;
    other_run.order_id = "foreign-4";
    other_run.client_order_id = "kst-other-1";
    other_run.symbol = kSymbol;
    other_run.quantity = types::Decimal::FromInt(1);
    other_run.state = types::OrderState::kFilled;
    venue->order_states["foreign-4"] = other_run;
    venue->order_states["order-1"] =
        StatusOf("order-1", types::OrderState::kFilled, 1);

    auto f_own = FillAt("f-own", 6);
    f_own.order_id = "order-1";
    auto f_adopted = FillAt("f-adopted", 6);
    f_adopted.order_id = "adopted-2";
    auto f_timeout = FillAt("f-timeout", 6);
    f_timeout.order_id = "timeout-3";
    auto f_foreign = FillAt("f-foreign", 7);
    f_foreign.order_id = "foreign-4";

    venue->fills = {f_own, f_adopted, f_timeout, f_foreign};
    // First poll: GetOrder fails transiently with kNetwork, so f-own and
    // f-adopted pass immediately (known IDs) while f-timeout and f-foreign
    // wait as kUnverified without advancing the cursor past hour 6!
    venue->get_order_error = ErrorCategory::kNetwork;

    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills,
              (std::vector<std::string>{"f-own", "f-adopted"}));

    // Second poll: GetOrder recovers; timeout-3 has our kst-run77- prefix, so
    // f-timeout is delivered while f-foreign is ignored with one warning.
    venue->get_order_error.reset();
    types::OrderStatus timeout_order = other_run;
    timeout_order.order_id = "timeout-3";
    timeout_order.client_order_id = "kst-run77-5";
    venue->order_states["timeout-3"] = timeout_order;

    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills,
              (std::vector<std::string>{"f-own", "f-adopted", "f-timeout"}));
    const int calls_after_second = venue->get_order_calls;

    // Third poll: foreign-4 is cached, so neither GetOrder nor the warning
    // repeats.
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(venue->get_order_calls, calls_after_second);
    runner->End();

    const auto foreign_warns = std::ranges::count_if(logs, [](const auto& e) {
        return e.first == Level::kWarn &&
               e.second.find("foreign order 'foreign-4'") != std::string::npos;
    });
    EXPECT_EQ(foreign_warns, 1);
}

TEST_F(RunnerTest,
       UnverifiedMiddleFillIsNotOrphanedOrDroppedStaleWhenEarlierFillRecovers) {
    venue->shared_account_fills = true;
    venue->client_id_prefix = "kst-run99-";
    strategy->orders_on_start = 1;  // places "order-1"

    types::Fill f_a = FillAt("f-a", 5);
    f_a.time = Hour(5) + std::chrono::minutes(1);
    f_a.order_id = "ord-a";

    types::Fill f_b = FillAt("f-b", 5);
    f_b.time = Hour(5) + std::chrono::minutes(2);
    f_b.order_id = "ord-b";

    // Owned fill C is 18 minutes (> kSeenFillHorizon = 10 min) after B!
    types::Fill f_c = FillAt("f-c", 5);
    f_c.time = Hour(5) + std::chrono::minutes(20);
    f_c.order_id = "order-1";

    venue->fills = {f_a, f_b, f_c};
    venue->per_order_errors["ord-a"] = ErrorCategory::kRateLimit;
    venue->per_order_errors["ord-b"] = ErrorCategory::kRateLimit;

    Build();
    ASSERT_OK(runner->Begin());

    // Drain 1: first Poll() delivers C and clamps cursor to 05:01; Drain()'s
    // follow-up Poll() queries 05:01 and stops with 0 new deliveries.
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"f-c"}));
    EXPECT_EQ(venue->last_fills_since.load(),
              Hour(5) + std::chrono::minutes(1));

    // Drain 2: A recovers while B is still rate-limited. First Poll() delivers
    // A, does NOT drop B as stale despite C at 05:20, and clamps cursor to
    // 05:02 (verified by Drain()'s follow-up Poll() querying 05:02, not 05:20)!
    venue->per_order_errors.erase("ord-a");
    types::OrderStatus ord_a;
    ord_a.order_id = "ord-a";
    ord_a.symbol = kSymbol;
    ord_a.client_order_id = "kst-run99-10";
    ord_a.quantity = types::Decimal::FromInt(1);
    ord_a.state = types::OrderState::kFilled;
    venue->order_states["ord-a"] = ord_a;

    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"f-c", "f-a"}));
    EXPECT_EQ(venue->last_fills_since.load(),
              Hour(5) + std::chrono::minutes(2));

    // Drain 3: B recovers, is delivered without loss, and cursor advances to
    // 05:20!
    venue->per_order_errors.erase("ord-b");
    types::OrderStatus ord_b = ord_a;
    ord_b.order_id = "ord-b";
    ord_b.client_order_id = "kst-run99-11";
    venue->order_states["ord-b"] = ord_b;

    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(venue->last_fills_since.load(),
              Hour(5) + std::chrono::minutes(20));
    EXPECT_EQ(strategy->fills, (std::vector<std::string>{"f-c", "f-a", "f-b"}));
    runner->End();
}

TEST_F(RunnerTest,
       HoldingsCheckCoversEquityShortsPositionErrorsAndMissedStartupBaseline) {
    using Level = strategy::LogContext::Level;
    kestrel::testing::Notices notices;

    // 1. Equity symbol ("SPY", non-pair) without [risk]: transient GetPositions
    // failure warns without false-positive strike; unexpected short position
    // triggers Warn on strike 1 and Error + Notice on strike 2.
    {
        std::vector<std::pair<Level, std::string>> logs;
        types::Timestamp sim_now = Hour(5);

        auto eq_venue = std::make_shared<RecordingVenue>();
        eq_venue->balances = {
            {"USD", kestrel::testing::D("10000"), kestrel::testing::D("10000"),
             {}},
        };

        auto strat_owner = std::make_unique<RecordingStrategy>();
        strat_owner->requirements.symbols = {"SPY"};
        strat_owner->requirements.bar_timeframes = {Timeframe::kH1};
        strat_owner->requirements.warmup_bars = 1;

        strategy::RunnerOptions opts;
        opts.fill_poll_interval = std::chrono::milliseconds::zero();
        opts.fill_backstop_interval = std::chrono::milliseconds::zero();
        opts.quote_stream_down = std::chrono::milliseconds::zero();
        opts.stale_quote_warning = std::chrono::milliseconds::zero();
        opts.late_bar_error = std::chrono::milliseconds::zero();
        opts.holdings_check_interval = std::chrono::minutes(5);
        opts.max_idle_sleep = std::chrono::milliseconds(1);
        opts.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });

        std::unique_ptr<strategy::Runner> r;
        int step = 0;
        opts.on_loop_turn = [&] {
            ++step;
            if (step == 1) {
                // Transient GetPositions failure across 2 checks -> no strike!
                eq_venue->fail_reads = true;
                sim_now += std::chrono::minutes(5);
            } else if (step == 2) {
                sim_now += std::chrono::minutes(5);
            } else if (step == 3) {
                // GetPositions recovers revealing an unexpected -10 SPY short!
                eq_venue->fail_reads = false;
                eq_venue->positions = {
                    {"SPY", kestrel::testing::D("-10"),
                     kestrel::testing::D("500"), {}},
                };
                sim_now += std::chrono::minutes(5);
            } else if (step == 4) {
                sim_now += std::chrono::minutes(5);
            } else {
                r->Stop();
            }
        };

        r = std::make_unique<strategy::Runner>(data, eq_venue,
                                               std::move(strat_owner), opts,
                                               [&sim_now] { return sim_now; });
        ASSERT_OK(r->Run());

        const auto count = [&](Level lvl, std::string_view needle) {
            return std::ranges::count_if(logs, [&](const auto& e) {
                return e.first == lvl &&
                       e.second.find(needle) != std::string::npos;
            });
        };
        EXPECT_EQ(count(Level::kWarn, "could not read account holdings"), 2);
        EXPECT_EQ(count(Level::kWarn, "holdings mismatch on SPY"), 1);
        EXPECT_EQ(count(Level::kError, "holdings mismatch persisted on SPY"),
                  1);
        EXPECT_EQ(notices.Count("holdings mismatch persisted on SPY"), 1u);
    }

    // 2. Startup GetBalances failure logs a warning at Begin(); if a fill
    // arrives before baseline is established, CheckHoldings warns once, sets
    // mReconcileHoldings = false, and stops polling GetBalances().
    {
        std::vector<std::pair<Level, std::string>> logs;
        types::Timestamp sim_now = Hour(5);

        auto v = std::make_shared<RecordingVenue>();
        v->pushes = true;
        v->fail_balances = true;

        auto strat_owner = std::make_unique<RecordingStrategy>();
        strat_owner->requirements.symbols = {kSymbol};
        strat_owner->requirements.bar_timeframes = {Timeframe::kH1};
        strat_owner->requirements.warmup_bars = 1;

        strategy::RunnerOptions opts;
        opts.fill_poll_interval = std::chrono::milliseconds::zero();
        opts.fill_backstop_interval = std::chrono::milliseconds::zero();
        opts.quote_stream_down = std::chrono::milliseconds::zero();
        opts.stale_quote_warning = std::chrono::milliseconds::zero();
        opts.late_bar_error = std::chrono::milliseconds::zero();
        opts.holdings_check_interval = std::chrono::minutes(5);
        opts.max_idle_sleep = std::chrono::milliseconds(1);
        opts.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });

        std::unique_ptr<strategy::Runner> r;
        int step = 0;
        int calls_after_disable = 0;
        opts.on_loop_turn = [&] {
            ++step;
            if (step == 1) {
                v->fail_balances = false;
                v->Push(trading::ExecutionUpdate{FillAt("f-early", 5), {}});
                sim_now += std::chrono::minutes(5);
            } else if (step == 2) {
                // Previous turn pushed f-early; next turn runs CheckHoldings
                // after HandleExecution delivered f-early -> disables!
                sim_now += std::chrono::minutes(5);
            } else if (step == 3) {
                calls_after_disable = v->get_balances_calls;
                sim_now += std::chrono::minutes(5);
            } else if (step == 4) {
                sim_now += std::chrono::minutes(5);
            } else {
                r->Stop();
            }
        };

        r = std::make_unique<strategy::Runner>(
            data, v, std::move(strat_owner), opts,
            [&sim_now] { return sim_now; });
        ASSERT_OK(r->Run());

        const auto count = [&](Level lvl, std::string_view needle) {
            return std::ranges::count_if(logs, [&](const auto& e) {
                return e.first == lvl &&
                       e.second.find(needle) != std::string::npos;
            });
        };
        EXPECT_EQ(count(Level::kWarn, "could not read starting balances"), 1);
        EXPECT_EQ(count(Level::kWarn, "disabling holdings reconciliation"), 1);
        EXPECT_EQ(v->get_balances_calls, calls_after_disable);
        EXPECT_EQ(calls_after_disable, 1);  // only the single Begin() attempt!
    }

    // 3. MarketMaker resting quotes (BusyWithOrders() == false): when a resting
    // quote fills between the last GetFills and GetBalances() on two
    // consecutive CheckHoldings passes, CheckHoldings re-polls GetFills,
    // delivers the fills, and skips both strikes (0 warnings, 0 false alerts).
    {
        std::vector<std::pair<Level, std::string>> logs;
        types::Timestamp sim_now = Hour(5);

        strategy::MarketMakerParams mm_params;
        mm_params.symbol = kSymbol;
        mm_params.quantity = kestrel::testing::D("1");
        mm_params.half_spread_bps = kestrel::testing::D("20");
        mm_params.max_inventory = kestrel::testing::D("10");
        auto mm = std::make_unique<strategy::MarketMaker>(mm_params);

        auto v = std::make_shared<RecordingVenue>();
        v->ack_state = types::OrderState::kNew;
        v->cancel_result = trading::CancelOutcome::kCancelled;
        v->balances = {
            {"BTC", kestrel::testing::D("2"), kestrel::testing::D("2"), {}},
            {"USD", kestrel::testing::D("100000"),
             kestrel::testing::D("100000"), {}},
        };

        strategy::RunnerOptions opts;
        opts.fill_poll_interval = std::chrono::milliseconds::zero();
        opts.fill_backstop_interval = std::chrono::milliseconds::zero();
        opts.quote_stream_down = std::chrono::milliseconds::zero();
        opts.stale_quote_warning = std::chrono::milliseconds::zero();
        opts.late_bar_error = std::chrono::milliseconds::zero();
        opts.holdings_check_interval = std::chrono::minutes(5);
        opts.max_idle_sleep = std::chrono::milliseconds(1);
        opts.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });

        std::unique_ptr<strategy::Runner> r;
        int step = 0;
        const auto find_last_buy_id = [&]() -> std::string {
            for (std::size_t i = v->orders.size(); i > 0; --i) {
                if (v->orders[i - 1].side == types::Side::kBuy) {
                    return "order-" + std::to_string(i);
                }
            }
            return "order-1";
        };
        const auto push_quote = [&] {
            types::Quote q;
            q.symbol = kSymbol;
            q.bid = kestrel::testing::D("9990");
            q.ask = kestrel::testing::D("10010");
            q.received_time = sim_now;
            data->quote_callback(q);
        };
        opts.on_loop_turn = [&] {
            ++step;
            if (step == 1) {
                push_quote();
            } else if (step == 2) {
                // Resting bid filled right before CheckHoldings reads balances:
                // account has 3 BTC while strategy still thinks 2 BTC.
                types::Fill f1;
                f1.fill_id = "mm-fill-1";
                f1.order_id = find_last_buy_id();
                f1.symbol = kSymbol;
                f1.side = types::Side::kBuy;
                f1.quantity = kestrel::testing::D("1");
                f1.price = kestrel::testing::D("9980");
                f1.time = sim_now + std::chrono::minutes(4);
                v->fills.push_back(f1);
                v->balances[0].total = v->balances[0].available =
                    kestrel::testing::D("3");
                sim_now += std::chrono::minutes(5);
            } else if (step == 3) {
                // Push a quote so MarketMaker posts its next resting bid.
                push_quote();
            } else if (step == 4) {
                // Next interval: another 1 BTC fill lands between GetFills and
                // GetBalances (account -> 4 BTC while strategy thinks 3 BTC).
                types::Fill f2;
                f2.fill_id = "mm-fill-2";
                f2.order_id = find_last_buy_id();
                f2.symbol = kSymbol;
                f2.side = types::Side::kBuy;
                f2.quantity = kestrel::testing::D("1");
                f2.price = kestrel::testing::D("9980");
                f2.time = sim_now + std::chrono::minutes(4);
                v->fills.push_back(f2);
                v->balances[0].total = v->balances[0].available =
                    kestrel::testing::D("4");
                sim_now += std::chrono::minutes(5);
            } else if (step == 5) {
                // Retry check 5 s later sees 4 BTC == 4 BTC cleanly!
                sim_now += std::chrono::seconds(10);
            } else {
                r->Stop();
            }
        };

        r = std::make_unique<strategy::Runner>(
            data, v, std::move(mm), opts, [&sim_now] { return sim_now; });
        ASSERT_OK(r->Run());

        const auto count = [&](Level lvl, std::string_view needle) {
            return std::ranges::count_if(logs, [&](const auto& e) {
                return e.first == lvl &&
                       e.second.find(needle) != std::string::npos;
            });
        };
        EXPECT_GE(v->get_fills_calls, 2);
        EXPECT_EQ(count(Level::kWarn, "holdings mismatch"), 0);
        EXPECT_EQ(count(Level::kError, "holdings mismatch"), 0);
        EXPECT_EQ(notices.Count("market_maker: holdings mismatch"), 0u);
    }
}

TEST_F(RunnerTest,
       StaleInFlightPollerDoesNotClearPendingUnverifiedFromCheckHoldings) {
    struct SyncedVenue : RecordingVenue {
        std::mutex mu;
        types::Result<std::vector<types::OrderStatus>> GetOpenOrders()
            override {
            if (before_get_open_orders) {
                before_get_open_orders();
            }
            std::lock_guard lock(mu);
            return open_orders;
        }
        using trading::TradingVenue::GetOrder;
        types::Result<types::OrderStatus> GetOrder(
            const std::string& order_id) override {
            std::lock_guard lock(mu);
            return RecordingVenue::GetOrder(order_id);
        }
        types::Result<std::vector<types::Fill>> GetFills(
            types::Timestamp since) override {
            std::lock_guard lock(mu);
            return RecordingVenue::GetFills(since);
        }
        types::Result<std::vector<types::Balance>> GetBalances() override {
            std::lock_guard lock(mu);
            return RecordingVenue::GetBalances();
        }
    };

    auto v = std::make_shared<SyncedVenue>();
    v->shared_account_fills = true;
    v->client_id_prefix = "kst-run77-";
    v->ack_state = types::OrderState::kNew;
    v->balances = {
        {"BTC", kestrel::testing::D("1"), kestrel::testing::D("1"), {}},
        {"USD", kestrel::testing::D("10000"), kestrel::testing::D("10000"), {}},
    };

    types::OrderStatus resting;
    resting.order_id = "order-1";
    resting.symbol = kSymbol;
    resting.side = types::Side::kBuy;
    resting.type = types::OrderType::kLimit;
    resting.quantity = kestrel::testing::D("1");
    resting.state = types::OrderState::kNew;
    v->open_orders = {resting};

    auto strat_owner = std::make_unique<RecordingStrategy>();
    auto* strat = strat_owner.get();
    strat->requirements.symbols = {kSymbol};
    strat->requirements.bar_timeframes = {Timeframe::kH1};
    strat->requirements.warmup_bars = 1;
    strat->orders_on_start = 1;  // tracks resting "order-1"

    std::atomic<types::Timestamp> sim_now{Hour(5)};
    std::promise<void> poller_paused_in_orders;
    std::promise<void> release_poller;
    auto paused_fut = poller_paused_in_orders.get_future();
    auto release_fut = release_poller.get_future().share();
    std::atomic<bool> hooked_first_poll{false};

    v->before_get_open_orders = [&] {
        if (!hooked_first_poll.exchange(true)) {
            poller_paused_in_orders.set_value();
            release_fut.wait();
        }
    };

    strategy::RunnerOptions opts;
    opts.fill_poll_interval = std::chrono::milliseconds(5);
    opts.quote_stream_down = std::chrono::milliseconds::zero();
    opts.stale_quote_warning = std::chrono::milliseconds::zero();
    opts.late_bar_error = std::chrono::milliseconds::zero();
    opts.holdings_check_interval = std::chrono::minutes(5);
    opts.max_idle_sleep = std::chrono::milliseconds(2);

    std::unique_ptr<strategy::Runner> r;
    int step = 0;
    bool released = false;
    bool healed = false;
    opts.on_loop_turn = [&] {
        ++step;
        if (step == 1) {
            // Wait until the poller has finished FetchFills(seq=1, empty) and
            // is paused in FetchOrders(). Then inject [f-unver@05:02,
            // f-own@05:04] + balance drift so CheckHoldings runs FetchFills
            // (seq=2) on the next turn BEFORE PolledEvent(seq=1) is queued!
            paused_fut.wait();
            std::lock_guard lock(v->mu);
            types::Fill f_unver = FillAt("f-unver", 5);
            f_unver.time = Hour(5) + std::chrono::minutes(2);
            f_unver.order_id = "ord-unver";
            types::Fill f_own = FillAt("f-own", 5);
            f_own.time = Hour(5) + std::chrono::minutes(4);
            f_own.order_id = "order-1";
            v->fills = {f_unver, f_own};
            v->per_order_errors["ord-unver"] = ErrorCategory::kRateLimit;
            v->balances[0].total = v->balances[0].available =
                kestrel::testing::D("3");
            sim_now.store(Hour(5) + std::chrono::minutes(5));
        } else if (!released) {
            // CheckHoldings just ran FetchFills(seq=2): delivered f-own@05:04
            // and clamped mFillCursor at 05:02 (mPendingUnverified = 05:02).
            // Now let the stale in-flight PolledEvent(seq=1) enqueue & run!
            released = true;
            release_poller.set_value();
        } else if (!healed && step >= 5) {
            // Stale PolledEvent(seq=1) has been processed; heal ord-unver so a
            // fresh poll recovers f-unver@05:02 (which would be lost if seq=1
            // had cleared mPendingUnverified and jumped mFillCursor to 05:04).
            healed = true;
            std::lock_guard lock(v->mu);
            v->per_order_errors.erase("ord-unver");
            types::OrderStatus ok_ord;
            ok_ord.order_id = "ord-unver";
            ok_ord.symbol = kSymbol;
            ok_ord.client_order_id = "kst-run77-2";
            ok_ord.quantity = kestrel::testing::D("1");
            ok_ord.state = types::OrderState::kFilled;
            v->order_states["ord-unver"] = ok_ord;
        } else if (healed && strat->fills.size() >= 2) {
            r->Stop();
        } else if (step > 400) {
            r->Stop();
        }
    };

    r = std::make_unique<strategy::Runner>(
        data, v, std::move(strat_owner), opts,
        [&sim_now] { return sim_now.load(); });
    ASSERT_OK(r->Run());
    EXPECT_EQ(strat->fills, (std::vector<std::string>{"f-own", "f-unver"}));
}

TEST_F(RunnerTest, RecordsStrategyOrdersOcoLegsAndRiskGateMarketCloses) {
    class OrderAndOcoStrategy : public strategy::Strategy {
       public:
        std::string_view Name() const override { return "order-oco"; }
        Requirements Needs() const override {
            Requirements r;
            r.symbols = {kSymbol};
            r.bar_timeframes = {Timeframe::kH1};
            return r;
        }
        void OnBar(strategy::Context& ctx, const types::Symbol&, Timeframe,
                   const types::Bar& bar) override {
            if (bar.close == types::Decimal::FromInt(100)) {
                types::OrderRequest buy;
                buy.symbol = "btc/usd";  // normalized to BTC/USD in run_orders
                buy.side = types::Side::kBuy;
                buy.type = types::OrderType::kMarket;
                buy.quantity = types::Decimal::FromInt(2);
                buy.client_order_id = "kst-9-1";
                (void)ctx.Venue().PlaceOrder(buy);

                types::OcoRequest oco;
                oco.symbol = kSymbol;
                oco.side = types::Side::kSell;
                oco.quantity = types::Decimal::FromInt(1);
                oco.limit_price = types::Decimal::FromInt(110);
                oco.stop_price = types::Decimal::FromInt(95);
                (void)ctx.Venue().PlaceOco(oco);
            }
        }
    };

    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    options.trade_log = log;
    trading::RiskLimits limits;
    limits.max_loss_per_position = types::Decimal::FromInt(15);
    limits.watch_interval = std::chrono::milliseconds::zero();
    options.risk = limits;

    venue->oco = true;
    venue->balances = {types::Balance{
        "BTC", types::Decimal::FromInt(2), types::Decimal::FromInt(2),
        types::Decimal()}};

    types::Timestamp now = Hour(1);
    auto custom = std::make_unique<OrderAndOcoStrategy>();
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(custom), options, [&now] { return now; });

    ASSERT_OK(runner->Begin());

    types::Bar entry_bar;
    entry_bar.open_time = Hour(2);
    entry_bar.open = entry_bar.high = entry_bar.low = entry_bar.close =
        types::Decimal::FromInt(100);
    data->bar_callback(kSymbol, Timeframe::kH1, entry_bar);
    // The market buy fills at 100 so the risk gate holds 2 BTC @ 100.
    types::Fill buy_fill = FillAt("fill-entry", 2);
    buy_fill.order_id = "order-1";
    buy_fill.quantity = types::Decimal::FromInt(2);
    buy_fill.price = types::Decimal::FromInt(100);
    venue->fills = {buy_fill};
    EXPECT_TRUE(runner->Drain());

    // Price drops to 90 -> unrealized loss 2 * (100 - 90) = 20 >= 15 triggers
    // RiskGatedVenue::Close market sell, which bypasses OrderTracker and still
    // records via SetCloseCallback.
    now = Hour(3);
    types::Bar crash_bar;
    crash_bar.open_time = Hour(3);
    crash_bar.open = crash_bar.high = crash_bar.low = crash_bar.close =
        types::Decimal::FromInt(90);
    data->bar_callback(kSymbol, Timeframe::kH1, crash_bar);
    EXPECT_TRUE(runner->Drain());
    runner->End();

    // 1 market buy + 2 OCO legs (limit + stop) + 1 risk-gate market sell = 4.
    ASSERT_EQ(log->orders.size(), 4u);
    EXPECT_EQ(log->orders[0].venue, "recording");
    EXPECT_EQ(log->orders[0].order_id, "order-1");
    EXPECT_EQ(log->orders[0].client_order_id, "kst-9-1");
    EXPECT_EQ(log->orders[0].symbol, "BTC/USD");
    EXPECT_EQ(log->orders[0].side, types::Side::kBuy);
    EXPECT_EQ(log->orders[0].type, types::OrderType::kMarket);

    EXPECT_EQ(log->orders[1].order_id, "order-2");
    EXPECT_EQ(log->orders[1].side, types::Side::kSell);
    EXPECT_EQ(log->orders[1].type, types::OrderType::kLimit);

    EXPECT_EQ(log->orders[2].order_id, "order-3");
    EXPECT_EQ(log->orders[2].side, types::Side::kSell);
    EXPECT_EQ(log->orders[2].type, types::OrderType::kStop);

    EXPECT_EQ(log->orders[3].order_id, "order-4");
    EXPECT_EQ(log->orders[3].side, types::Side::kSell);
    EXPECT_EQ(log->orders[3].type, types::OrderType::kMarket);
}

TEST_F(RunnerTest, QuietPushLoopWakesPromptlyToFlushQueuedRestingOrders) {
    class RestingOnStartStrategy : public strategy::Strategy {
       public:
        std::string_view Name() const override { return "resting-start"; }
        Requirements Needs() const override {
            Requirements r;
            r.symbols = {kSymbol};
            r.quotes = true;
            return r;
        }
        void OnStart(strategy::Context& ctx) override {
            types::OrderRequest limit;
            limit.symbol = kSymbol;
            limit.side = types::Side::kBuy;
            limit.type = types::OrderType::kLimit;
            limit.quantity = types::Decimal::FromInt(1);
            limit.limit_price = types::Decimal::FromInt(99);
            (void)ctx.Venue().PlaceOrder(limit);
        }
    };

    class StopOnOrderWriteLog : public kestrel::testing::FakeTradeLog {
       public:
        strategy::Runner* target = nullptr;
        types::Result<void> WriteOrders(
            std::span<const types::RecordedOrder> batch) override {
            auto res = FakeTradeLog::WriteOrders(batch);
            if (target && !orders.empty()) {
                target->Stop();
            }
            return res;
        }
    };

    auto log = std::make_shared<StopOnOrderWriteLog>();
    options.trade_log = log;
    options.fill_poll_interval = std::chrono::minutes(1);
    options.stale_quote_warning = std::chrono::milliseconds::zero();
    venue->pushes = true;

    runner = std::make_unique<strategy::Runner>(
        data, venue, std::make_unique<RestingOnStartStrategy>(), options);
    log->target = runner.get();

    const auto start = std::chrono::steady_clock::now();
    ASSERT_OK(runner->Run());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    // Woke via HasQueuedOrders() after ~1s instead of the 10-60s idle checks.
    EXPECT_LT(elapsed, std::chrono::seconds(4));
    ASSERT_EQ(log->orders.size(), 1u);
    EXPECT_EQ(log->orders[0].order_id, "order-1");
}

TEST_F(RunnerTest,
       MissingOrderPollsResetsOnRecoveryIgnoresNetworkAndPreservesMetadata) {
    using kestrel::testing::D;
    using Level = strategy::LogContext::Level;

    class FullStatusStrategy : public strategy::Strategy {
       public:
        std::string_view Name() const override { return "full-status"; }
        Requirements Needs() const override {
            Requirements r;
            r.symbols = {kSymbol};
            r.bar_timeframes = {Timeframe::kH1};
            return r;
        }
        void OnStart(strategy::Context& ctx) override {
            types::OrderRequest req;
            req.symbol = kSymbol;
            req.side = types::Side::kSell;
            req.type = types::OrderType::kLimit;
            req.quantity = D("1.5");
            req.limit_price = D("99.50");
            req.client_order_id = "kst-run59-1";
            ASSERT_OK(ctx.Venue().PlaceOrder(req));
        }
        void OnFill(strategy::Context&, const types::Fill& f) override {
            fills.push_back(f);
        }
        void OnOrderUpdate(strategy::Context&,
                           const types::OrderStatus& s) override {
            statuses.push_back(s);
        }
        std::vector<types::Fill> fills;
        std::vector<types::OrderStatus> statuses;
    };

    // Part A: brief 2-poll kNotFound recovered via GetOpenOrders, then 2-poll
    // kNotFound recovered via GetOrder(kFilled) -> zero errors, real kFilled.
    {
        std::vector<std::pair<Level, std::string>> logs;
        options = strategy::RunnerOptions{};
        options.missing_order_polls = 3;
        options.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });
        venue = std::make_shared<RecordingVenue>();
        auto strat_owner = std::make_unique<FullStatusStrategy>();
        auto* strat = strat_owner.get();
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(strat_owner), options,
            [] { return Hour(5); });
        ASSERT_OK(runner->Begin());

        EXPECT_TRUE(runner->Drain());  // kNotFound 1/3
        EXPECT_TRUE(runner->Drain());  // kNotFound 2/3
        EXPECT_TRUE(strat->statuses.empty());

        // Reappears in GetOpenOrders unchanged: resets kNotFound count to 0.
        types::OrderStatus open_ord;
        open_ord.order_id = "order-1";
        open_ord.symbol = kSymbol;
        open_ord.side = types::Side::kSell;
        open_ord.type = types::OrderType::kLimit;
        open_ord.quantity = D("1.5");
        open_ord.state = types::OrderState::kNew;
        venue->open_orders = {open_ord};
        EXPECT_TRUE(runner->Drain());
        EXPECT_TRUE(strat->statuses.empty());

        // Leaves GetOpenOrders again for 2 polls -> still < 3 (reset worked!).
        venue->open_orders.clear();
        EXPECT_TRUE(runner->Drain());  // kNotFound 1/3
        EXPECT_TRUE(runner->Drain());  // kNotFound 2/3
        EXPECT_TRUE(strat->statuses.empty());

        // Poll 3 of second gap: venue finishes moving order to closed kFilled.
        types::Fill f = FillAt("f-recovered", 6);
        f.order_id = "order-1";
        f.side = types::Side::kSell;
        f.quantity = D("1.5");
        venue->fills = {f};
        open_ord.state = types::OrderState::kFilled;
        open_ord.filled_quantity = D("1.5");
        venue->order_states["order-1"] = open_ord;
        EXPECT_TRUE(runner->Drain());
        runner->End();

        ASSERT_EQ(strat->fills.size(), 1u);
        ASSERT_EQ(strat->statuses.size(), 1u);
        EXPECT_EQ(strat->statuses[0].state, types::OrderState::kFilled);
        const bool any_error = std::ranges::any_of(
            logs, [](const auto& e) { return e.first == Level::kError; });
        EXPECT_FALSE(any_error);
    }

    // Part B: GetOrder(kNew), pushed update, and transient kNetwork /
    // kRateLimit errors do not advance kNotFound count; 3 consecutive
    // kNotFound answers emit complete terminal metadata, and a late fill on a
    // shared-account venue is still accepted by OwnedOrders.
    {
        std::vector<std::pair<Level, std::string>> logs;
        options = strategy::RunnerOptions{};
        options.missing_order_polls = 3;
        options.log = strategy::LogContext(
            "", [&](Level level, std::string_view line) {
                logs.emplace_back(level, std::string(line));
            });
        venue = std::make_shared<RecordingVenue>();
        venue->pushes = true;
        venue->shared_account_fills = true;
        venue->client_id_prefix = "kst-run59-";
        auto strat_owner = std::make_unique<FullStatusStrategy>();
        auto* strat = strat_owner.get();
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(strat_owner), options,
            [] { return Hour(5); });
        ASSERT_OK(runner->Begin());

        EXPECT_TRUE(runner->Drain());  // kNotFound 1/3
        EXPECT_TRUE(runner->Drain());  // kNotFound 2/3

        // Successful GetOrder(kNew) resets kNotFound count to 0.
        types::OrderStatus resting;
        resting.order_id = "order-1";
        resting.symbol = kSymbol;
        resting.quantity = D("1.5");
        resting.state = types::OrderState::kNew;
        venue->order_states["order-1"] = resting;
        EXPECT_TRUE(runner->Drain());
        venue->order_states.erase("order-1");

        EXPECT_TRUE(runner->Drain());  // kNotFound 1/3
        EXPECT_TRUE(runner->Drain());  // kNotFound 2/3

        // Pushed partial fill + status resets kNotFound count to 0.
        types::Fill part = FillAt("f-part", 6);
        part.order_id = "order-1";
        part.side = types::Side::kSell;
        part.quantity = D("0.4");
        types::OrderStatus pushed_part = resting;
        pushed_part.state = types::OrderState::kPartiallyFilled;
        pushed_part.filled_quantity = D("0.4");
        venue->Push(trading::ExecutionUpdate{part, pushed_part});
        // Drain processes pushed event (resetting to 0), then polls (1/3).
        EXPECT_TRUE(runner->Drain());
        ASSERT_EQ(strat->statuses.size(), 1u);
        EXPECT_EQ(strat->statuses[0].state,
                  types::OrderState::kPartiallyFilled);

        // Transient non-kNotFound errors neither increment nor reset (stays 1).
        venue->get_order_error = ErrorCategory::kNetwork;
        EXPECT_TRUE(runner->Drain());
        venue->get_order_error = ErrorCategory::kRateLimit;
        EXPECT_TRUE(runner->Drain());
        venue->get_order_error.reset();
        EXPECT_EQ(strat->statuses.size(), 1u);

        // Polls 2/3 and 3/3 of kNotFound end the order with full metadata.
        EXPECT_TRUE(runner->Drain());  // kNotFound 2/3
        EXPECT_EQ(strat->statuses.size(), 1u);
        EXPECT_TRUE(runner->Drain());  // kNotFound 3/3 -> kExpired!
        ASSERT_EQ(strat->statuses.size(), 2u);
        const auto& end = strat->statuses[1];
        EXPECT_EQ(end.order_id, "order-1");
        EXPECT_EQ(end.client_order_id, "kst-run59-1");
        EXPECT_EQ(end.symbol, kSymbol);
        EXPECT_EQ(end.side, types::Side::kSell);
        EXPECT_EQ(end.type, types::OrderType::kLimit);
        EXPECT_EQ(end.quantity, D("1.5"));
        EXPECT_EQ(end.filled_quantity, D("0.4"));
        EXPECT_EQ(end.limit_price, D("99.50"));
        EXPECT_EQ(end.state, types::OrderState::kExpired);
        ASSERT_TRUE(end.reason.has_value());
        EXPECT_NE(end.reason->find("not found"), std::string::npos);

        // A late fill arriving after expiry is still owned in OwnedOrders
        // despite GetOrder continuing to return kNotFound.
        types::Fill late = FillAt("f-late", 7);
        late.order_id = "order-1";
        late.side = types::Side::kSell;
        late.quantity = D("1.1");
        venue->fills = {late};
        EXPECT_TRUE(runner->Drain());
        runner->End();

        ASSERT_EQ(strat->fills.size(), 2u);
        EXPECT_EQ(strat->fills[1].fill_id, "f-late");
        const auto err_count = std::ranges::count_if(logs, [](const auto& e) {
            return e.first == Level::kError &&
                   e.second.find("not found on the venue") != std::string::npos;
        });
        EXPECT_EQ(err_count, 1);
    }

    // Part C: missing_order_polls = 0 clamps to 1.
    {
        options = strategy::RunnerOptions{};
        options.missing_order_polls = 0;
        venue = std::make_shared<RecordingVenue>();
        auto strat_owner = std::make_unique<FullStatusStrategy>();
        auto* strat = strat_owner.get();
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(strat_owner), options,
            [] { return Hour(5); });
        ASSERT_OK(runner->Begin());
        EXPECT_TRUE(runner->Drain());
        runner->End();
        ASSERT_EQ(strat->statuses.size(), 1u);
        EXPECT_EQ(strat->statuses[0].state, types::OrderState::kExpired);
    }
}

TEST_F(RunnerTest,
       MissingAndOverdueOrdersUnstickAllStrategyHelpersAndProtectPartials) {
    using kestrel::testing::D;

    // 1. SingleOrderPosition: a kNew order the venue no longer finds ends; an
    // acked-kFilled order the venue confirms filled waits for its late fill
    // rather than ending; and an acked-kFilled order part filled (0.4 of 1.0)
    // that the venue then answers not found ends with what arrived.
    {
        class PositionStrategy : public strategy::Strategy {
           public:
            PositionStrategy() : pos(kSymbol, D("1")) {}
            std::string_view Name() const override { return "pos-helper"; }
            Requirements Needs() const override {
                Requirements r;
                r.symbols = {kSymbol};
                r.bar_timeframes = {Timeframe::kH1};
                return r;
            }
            void OnBar(strategy::Context& ctx, const types::Symbol&, Timeframe,
                       const types::Bar&) override {
                if (!pos.Long()) {
                    pos.Buy(ctx);
                } else {
                    pos.Sell(ctx);
                }
            }
            void OnFill(strategy::Context& ctx,
                        const types::Fill& f) override {
                pos.OnFill(ctx, f);
            }
            void OnOrderUpdate(strategy::Context& ctx,
                               const types::OrderStatus& s) override {
                statuses.push_back(s);
                pos.OnOrderUpdate(ctx, s);
            }
            strategy::SingleOrderPosition pos;
            std::vector<types::OrderStatus> statuses;
        };

        options = strategy::RunnerOptions{};
        options.missing_order_polls = 2;
        options.overdue_fill_polls = 2;
        venue = std::make_shared<RecordingVenue>();
        auto strat_owner = std::make_unique<PositionStrategy>();
        auto* strat = strat_owner.get();
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(strat_owner), options,
            [] { return Hour(5); });
        ASSERT_OK(runner->Begin());

        // Bar 5 places order-1 (kNew); 2 kNotFound polls unstick Busy().
        data->Close(5);
        EXPECT_TRUE(runner->Drain());  // poll 1/2: still busy
        EXPECT_TRUE(strat->pos.Busy());
        EXPECT_TRUE(runner->Drain());  // poll 2/2: ended -> Busy() false!
        EXPECT_FALSE(strat->pos.Busy());
        EXPECT_FALSE(strat->pos.Long());

        // Bar 6 places order-2 acked kFilled; GetOrder confirms kFilled(1)
        // while GetFills has nothing yet. The fill is late, not lost: the
        // order stays out (no update) until its fill arrives.
        venue->ack_state = types::OrderState::kFilled;
        types::OrderStatus stuck_filled;
        stuck_filled.order_id = "order-2";
        stuck_filled.symbol = kSymbol;
        stuck_filled.side = types::Side::kBuy;
        stuck_filled.quantity = D("1");
        stuck_filled.filled_quantity = D("1");
        stuck_filled.state = types::OrderState::kFilled;
        venue->order_states["order-2"] = stuck_filled;
        data->Close(6);
        EXPECT_TRUE(runner->Drain());  // poll 1/2
        EXPECT_TRUE(strat->pos.Busy());
        EXPECT_TRUE(runner->Drain());  // poll 2/2: confirmed filled, waits
        EXPECT_TRUE(runner->Drain());
        EXPECT_TRUE(strat->pos.Busy());
        ASSERT_EQ(strat->statuses.size(), 1u);
        types::Fill f_late = FillAt("f-pos-late", 6);
        f_late.order_id = "order-2";
        f_late.side = types::Side::kBuy;
        f_late.quantity = D("1");
        venue->fills = {f_late};
        EXPECT_TRUE(runner->Drain());  // the late fill finishes it
        EXPECT_FALSE(strat->pos.Busy());
        EXPECT_TRUE(strat->pos.Long());
        EXPECT_EQ(strat->pos.Held(), D("1"));
        EXPECT_EQ(strat->statuses.size(), 1u);

        // Bar 7 sells with order-3, acked kFilled: 0.4 of it arrives, the rest
        // never does, and GetOrder answers not found: it ends with what
        // arrived, 0.6 still held.
        venue->fills.clear();
        data->Close(7);
        EXPECT_TRUE(runner->Drain());  // empty poll 1/2 before partial fill
        EXPECT_TRUE(strat->pos.Busy());
        types::Fill f_part = FillAt("f-pos-part", 7);
        f_part.order_id = "order-3";
        f_part.side = types::Side::kSell;
        f_part.quantity = D("0.4");
        venue->fills = {f_part};
        EXPECT_TRUE(runner->Drain());  // delivers 0.4 (resets!) + empty 1/2
        EXPECT_TRUE(strat->pos.Busy());
        EXPECT_TRUE(runner->Drain());  // empty poll 2/2 -> not found, ends
        EXPECT_FALSE(strat->pos.Busy());
        EXPECT_EQ(strat->pos.Held(), D("0.6"));
        ASSERT_EQ(strat->statuses.size(), 2u);
        EXPECT_EQ(strat->statuses[1].reason, "venue answered not found");
        runner->End();
    }

    // 2. SpotBook: an acked-kFilled order the venue confirms filled, with no
    // fill yet, keeps OrdersOut() (no phantom coins, no early end) until its
    // late fill arrives and counts it once.
    {
        class BookStrategy : public strategy::Strategy {
           public:
            BookStrategy() : book({kSymbol}, Timeframe::kH1) {}
            std::string_view Name() const override { return "book-helper"; }
            Requirements Needs() const override {
                Requirements r;
                r.symbols = {kSymbol};
                r.bar_timeframes = {Timeframe::kH1};
                return r;
            }
            void OnStart(strategy::Context& ctx) override {
                book.Place(ctx, kSymbol, types::Side::kBuy, D("2"));
            }
            void OnFill(strategy::Context&, const types::Fill& f) override {
                book.OnFill(f);
            }
            void OnOrderUpdate(strategy::Context&,
                               const types::OrderStatus& s) override {
                last_done = book.OnOrderUpdate(s);
            }
            strategy::SpotBook book;
            std::optional<strategy::SpotBook::Done> last_done;
        };

        options = strategy::RunnerOptions{};
        options.overdue_fill_polls = 2;
        venue = std::make_shared<RecordingVenue>();
        venue->ack_state = types::OrderState::kFilled;
        types::OrderStatus confirmed;
        confirmed.order_id = "order-1";
        confirmed.symbol = kSymbol;
        confirmed.quantity = D("2");
        confirmed.filled_quantity = D("2");
        confirmed.state = types::OrderState::kFilled;
        venue->order_states["order-1"] = confirmed;

        auto strat_owner = std::make_unique<BookStrategy>();
        auto* strat = strat_owner.get();
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(strat_owner), options,
            [] { return Hour(5); });
        ASSERT_OK(runner->Begin());
        EXPECT_TRUE(strat->book.OrdersOut());
        EXPECT_TRUE(runner->Drain());  // poll 1/2
        EXPECT_TRUE(strat->book.OrdersOut());
        EXPECT_TRUE(runner->Drain());  // poll 2/2: confirmed filled, waits
        EXPECT_TRUE(runner->Drain());
        EXPECT_TRUE(strat->book.OrdersOut());
        EXPECT_FALSE(strat->last_done.has_value());
        EXPECT_EQ(strat->book.Held(kSymbol), D("0"));

        // Late fill still lands cleanly without double-counting or suppression.
        types::Fill late = FillAt("f-book-late", 6);
        late.order_id = "order-1";
        late.side = types::Side::kBuy;
        late.quantity = D("2");
        venue->fills = {late};
        EXPECT_TRUE(runner->Drain());
        EXPECT_EQ(strat->book.Held(kSymbol), D("2"));
        EXPECT_FALSE(strat->book.OrdersOut());
        runner->End();
    }

    // 3. Breakout: (a) market entry acked kFilled with 0 fills unsticks
    // kEntering (BusyWithOrders() -> false); (b) market entry with 0.4 partial
    // fill and missing remainder transitions GoLong and places protective stop
    // on 0.4; (c) resting protective stop vanishing with kNotFound is replaced!
    {
        strategy::BreakoutParams bp;
        bp.symbol = kSymbol;
        bp.quantity = D("1");
        bp.timeframe = Timeframe::kH1;
        bp.setup = strategy::BreakoutParams::Setup::kRange;
        bp.range_bars = 2;
        bp.confirm = strategy::BreakoutParams::Confirm::kCloses;
        bp.confirm_closes = 1;
        bp.arm_bars = 2;
        bp.target_multiple = D("0");
        auto bo_owner = std::make_unique<strategy::Breakout>(bp);
        auto* bo = bo_owner.get();

        auto bdata = std::make_shared<FakeDataSource>();
        types::Bar b0;
        b0.open_time = Hour(3);
        b0.open = D("100");
        b0.high = D("101");
        b0.low = D("99");
        b0.close = D("100");
        types::Bar b1 = b0;
        b1.open_time = Hour(4);
        bdata->history = {b0, b1};

        options = strategy::RunnerOptions{};
        options.missing_order_polls = 2;
        options.overdue_fill_polls = 2;
        venue = std::make_shared<RecordingVenue>();
        venue->ack_state = types::OrderState::kFilled;

        runner = std::make_unique<strategy::Runner>(
            bdata, venue, std::move(bo_owner), options, [] { return Hour(5); });
        ASSERT_OK(runner->Begin());

        // Bar at H5 sets up range [99, 101] -> kWatching.
        types::Bar b2 = b0;
        b2.open_time = Hour(5);
        bdata->bar_callback(kSymbol, Timeframe::kH1, b2);
        EXPECT_TRUE(runner->Drain());

        // Bar at H6 closes at 102 (> trigger) -> places market entry order-1
        // (acked kFilled, 0 fills) -> stuck in kEntering until poll 2!
        types::Bar b3 = b0;
        b3.open_time = Hour(6);
        b3.high = D("103");
        b3.close = D("102");
        bdata->bar_callback(kSymbol, Timeframe::kH1, b3);
        EXPECT_TRUE(runner->Drain());  // poll 1/2
        ASSERT_EQ(venue->orders.size(), 1u);
        EXPECT_TRUE(bo->BusyWithOrders());
        EXPECT_TRUE(runner->Drain());  // poll 2/2 -> kExpired -> GoFlat!
        EXPECT_FALSE(bo->BusyWithOrders());

        // Re-arm on H7 and break out on H8 with a 0.4 partial fill on order-2
        // (acked kFilled), missing the remaining 0.6 -> GoLong places stop
        // order-3 (acked kNew) for 0.4!
        types::Bar b4 = b0;
        b4.open_time = Hour(7);
        b4.high = D("102");
        b4.low = D("100");
        b4.close = D("101");
        bdata->bar_callback(kSymbol, Timeframe::kH1, b4);
        EXPECT_TRUE(runner->Drain());

        types::Bar b5 = b4;
        b5.open_time = Hour(8);
        b5.high = D("105");
        b5.close = D("104");
        bdata->bar_callback(kSymbol, Timeframe::kH1, b5);
        EXPECT_TRUE(runner->Drain());  // places order-2; empty poll 1/2
        ASSERT_EQ(venue->orders.size(), 2u);
        EXPECT_TRUE(bo->BusyWithOrders());

        // Partial fill 0.4 resets overdue wait; switch ack_state to kNew so the
        // protective stop placed when order-2 expires rests as active!
        venue->ack_state = types::OrderState::kNew;
        types::Fill f_part = FillAt("f-bo-part", 8);
        f_part.order_id = "order-2";
        f_part.side = types::Side::kBuy;
        f_part.quantity = D("0.4");
        f_part.price = D("104");
        venue->fills = {f_part};
        EXPECT_TRUE(runner->Drain());  // delivers 0.4 (resets!) + empty 1/2
        EXPECT_TRUE(bo->BusyWithOrders());
        EXPECT_TRUE(runner->Drain());  // empty poll 2/2 -> GoLong + stop!
        EXPECT_FALSE(bo->BusyWithOrders());
        ASSERT_EQ(venue->orders.size(), 3u);
        EXPECT_EQ(venue->orders[2].type, types::OrderType::kStop);
        EXPECT_EQ(venue->orders[2].side, types::Side::kSell);
        EXPECT_EQ(venue->orders[2].quantity, D("0.4"));

        // Now order-3 (the resting protective stop) vanishes with kNotFound
        // twice -> Breakout receives kExpired and places replacement stop
        // order-4 (resting in open_orders so it stays protected)!
        venue->before_get_open_orders = [&] {
            if (venue->orders.size() >= 4u) {
                types::OrderStatus s4;
                s4.order_id = "order-4";
                s4.symbol = kSymbol;
                s4.side = types::Side::kSell;
                s4.type = types::OrderType::kStop;
                s4.quantity = D("0.4");
                s4.state = types::OrderState::kNew;
                venue->open_orders = {s4};
            }
        };
        EXPECT_TRUE(runner->Drain());  // order-3 kNotFound 2/2 (poll 1 ran in
                                       // prior Drain after GoLong!) -> order-4!
        ASSERT_EQ(venue->orders.size(), 4u);
        EXPECT_EQ(venue->orders[3].type, types::OrderType::kStop);
        EXPECT_EQ(venue->orders[3].quantity, D("0.4"));
        runner->End();
    }

    // 4. MarketMaker: stop-loss market exit acked kFilled with 0 fills and
    // GetOrder kNotFound clears mExit on overdue OnOrderUpdate(kExpired) while
    // mUnconfirmed prevents double-selling on subsequent quotes.
    {
        strategy::MarketMakerParams mp;
        mp.symbol = kSymbol;
        mp.quantity = D("0.5");
        mp.max_inventory = D("2");
        mp.half_spread_bps = D("10");
        mp.protection.stop_loss = true;
        mp.protection.stop_loss_bps = D("20");
        auto mm_owner = std::make_unique<strategy::MarketMaker>(mp);

        options = strategy::RunnerOptions{};
        options.overdue_fill_polls = 2;
        venue = std::make_shared<RecordingVenue>();
        venue->balances = {{"BTC", D("1"), D("1"), D("0")},
                           {"USD", D("10000"), D("10000"), D("0")}};
        types::Timestamp sim_now = Hour(5);
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(mm_owner), options,
            [&sim_now] { return sim_now; });
        ASSERT_OK(runner->Begin());

        // Deliver a 0.5 buy fill at 100 so MarketMaker holds +0.5 above start.
        types::Fill buy = FillAt("f-mm-buy", 5);
        buy.order_id = "ext-buy";
        buy.side = types::Side::kBuy;
        buy.quantity = D("0.5");
        buy.price = D("100");
        venue->fills = {buy};
        EXPECT_TRUE(runner->Drain());

        // Quote drops to 99.50/99.52 (50 bps > 20 bps stop_loss): MarketMaker
        // sends market sell exit (order-1, acked kFilled, GetOrder kNotFound).
        venue->ack_state = types::OrderState::kFilled;
        types::Quote q;
        q.symbol = kSymbol;
        q.bid = D("99.50");
        q.ask = D("99.52");
        data->quote_callback(q);
        EXPECT_TRUE(runner->Drain());  // poll 1/2
        venue->ack_state = types::OrderState::kNew;

        const auto market_sells = [&] {
            return std::ranges::count_if(venue->orders, [](const auto& r) {
                return r.type == types::OrderType::kMarket &&
                       r.side == types::Side::kSell;
            });
        };
        EXPECT_EQ(market_sells(), 1);

        // Poll 2/2 delivers kExpired(filled=0) for order-1; subsequent quote at
        // 99.50/99.52 must NOT send a duplicate market sell because order-1's
        // 0.5 remains in mUnconfirmed until balance reconciliation!
        EXPECT_TRUE(runner->Drain());  // poll 2/2 -> OnOrderUpdate(kExpired)
        sim_now += std::chrono::seconds(5);
        data->quote_callback(q);
        EXPECT_TRUE(runner->Drain());
        EXPECT_EQ(market_sells(), 1);
        runner->End();
    }
}

TEST_F(RunnerTest,
       LotRoundedOverdueFilledOrderDeliversRealFilledStatusWithoutError) {
    using kestrel::testing::D;
    using Level = strategy::LogContext::Level;

    class RoundedPosStrategy : public strategy::Strategy {
       public:
        RoundedPosStrategy() : pos(kSymbol, D("1")) {}
        std::string_view Name() const override { return "rounded-pos"; }
        Requirements Needs() const override {
            Requirements r;
            r.symbols = {kSymbol};
            r.bar_timeframes = {Timeframe::kH1};
            return r;
        }
        void OnStart(strategy::Context& ctx) override { pos.Buy(ctx); }
        void OnFill(strategy::Context& ctx, const types::Fill& f) override {
            pos.OnFill(ctx, f);
        }
        void OnOrderUpdate(strategy::Context& ctx,
                           const types::OrderStatus& s) override {
            statuses.push_back(s);
            pos.OnOrderUpdate(ctx, s);
        }
        strategy::SingleOrderPosition pos;
        std::vector<types::OrderStatus> statuses;
    };

    std::vector<std::pair<Level, std::string>> logs;
    options = strategy::RunnerOptions{};
    options.overdue_fill_polls = 3;
    options.log = strategy::LogContext(
        "", [&](Level level, std::string_view line) {
            logs.emplace_back(level, std::string(line));
        });

    venue = std::make_shared<RecordingVenue>();
    venue->ack_state = types::OrderState::kFilled;
    types::Fill rounded = FillAt("f-rounded", 5);
    rounded.order_id = "order-1";
    rounded.side = types::Side::kBuy;
    rounded.quantity = D("0.99");
    venue->fills = {rounded};

    types::OrderStatus filled_099;
    filled_099.order_id = "order-1";
    filled_099.symbol = kSymbol;
    filled_099.side = types::Side::kBuy;
    filled_099.quantity = D("1");
    filled_099.filled_quantity = D("0.99");
    filled_099.state = types::OrderState::kFilled;
    venue->order_states["order-1"] = filled_099;

    auto strat_owner = std::make_unique<RoundedPosStrategy>();
    auto* strat = strat_owner.get();
    runner = std::make_unique<strategy::Runner>(
        data, venue, std::move(strat_owner), options, [] { return Hour(5); });
    ASSERT_OK(runner->Begin());

    // Drain 1 delivers the 0.99 fill (resetting overdue counter to 0) and runs
    // follow-up empty poll 1/3; SingleOrderPosition still waits for 1.00.
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strat->pos.Busy());
    EXPECT_TRUE(strat->statuses.empty());

    // Drain 2 runs empty poll 2/3.
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(strat->pos.Busy());

    // Drain 3 hits 3/3, sees GetOrder == kFilled(0.99) <= seen 0.99, and
    // delivers real OnOrderUpdate(kFilled, 0.99) with zero ERROR logs.
    EXPECT_TRUE(runner->Drain());
    runner->End();

    EXPECT_FALSE(strat->pos.Busy());
    EXPECT_TRUE(strat->pos.Long());
    EXPECT_EQ(strat->pos.Held(), D("0.99"));
    ASSERT_EQ(strat->statuses.size(), 1u);
    EXPECT_EQ(strat->statuses[0].state, types::OrderState::kFilled);
    EXPECT_EQ(strat->statuses[0].filled_quantity, D("0.99"));
    const bool any_error = std::ranges::any_of(
        logs, [](const auto& entry) { return entry.first == Level::kError; });
    EXPECT_FALSE(any_error);
}

TEST_F(RunnerTest,
       QueuedPolledAndPushedOrderRacesPreserveRealUpdatesAndUnstick) {
    using kestrel::testing::D;

    struct PollStepper {
        std::mutex mu;
        std::condition_variable cv;
        bool armed = false;
        int entered = 0;
        int allowed = 0;
        bool released = false;

        ~PollStepper() { ReleaseAll(); }

        void Arm() {
            std::lock_guard lk(mu);
            armed = true;
        }
        void BeforePoll() {
            std::unique_lock lk(mu);
            if (!armed) {
                return;
            }
            const int my_poll = ++entered;
            cv.notify_all();
            cv.wait(lk, [&] { return released || my_poll <= allowed; });
        }
        void WaitEntered(int n) {
            std::unique_lock lk(mu);
            cv.wait(lk, [&] { return entered >= n; });
        }
        void AllowThroughAndWaitNext(int allow_poll) {
            std::unique_lock lk(mu);
            allowed = allow_poll;
            cv.notify_all();
            cv.wait(lk, [&] { return entered >= allow_poll + 1; });
        }
        void ReleaseAll() {
            std::lock_guard lk(mu);
            released = true;
            cv.notify_all();
        }
    };

    class GatedPosStrategy : public strategy::Strategy {
       public:
        explicit GatedPosStrategy(PollStepper& s)
            : stepper(s), pos(kSymbol, D("1")) {}
        std::string_view Name() const override { return "gated-pos"; }
        Requirements Needs() const override {
            Requirements r;
            r.symbols = {kSymbol};
            r.bar_timeframes = {Timeframe::kH1};
            return r;
        }
        void OnStart(strategy::Context& ctx) override {
            pos.Buy(ctx);
            stepper.Arm();
            started.set_value();
        }
        void OnBar(strategy::Context&, const types::Symbol&, Timeframe,
                   const types::Bar&) override {
            std::unique_lock lk(bar_mu);
            bar_parked = true;
            bar_cv.notify_all();
            bar_cv.wait(lk, [&] { return bar_released; });
        }
        void OnFill(strategy::Context& ctx, const types::Fill& f) override {
            std::lock_guard lk(state_mu);
            pos.OnFill(ctx, f);
            state_cv.notify_all();
        }
        void OnOrderUpdate(strategy::Context& ctx,
                           const types::OrderStatus& s) override {
            std::lock_guard lk(state_mu);
            statuses.push_back(s);
            pos.OnOrderUpdate(ctx, s);
            state_cv.notify_all();
        }
        void WaitParkedInBar() {
            std::unique_lock lk(bar_mu);
            bar_cv.wait(lk, [&] { return bar_parked; });
        }
        void ReleaseBar() {
            std::lock_guard lk(bar_mu);
            bar_released = true;
            bar_cv.notify_all();
        }

        PollStepper& stepper;
        std::promise<void> started;
        std::mutex bar_mu;
        std::condition_variable bar_cv;
        bool bar_parked = false;
        bool bar_released = false;

        std::mutex state_mu;
        std::condition_variable state_cv;
        strategy::SingleOrderPosition pos;
        std::vector<types::OrderStatus> statuses;
    };

    const auto make_opts = [] {
        strategy::RunnerOptions opts;
        opts.fill_poll_interval = std::chrono::milliseconds(1);
        opts.stale_quote_warning = std::chrono::milliseconds::zero();
        opts.holdings_check_interval = std::chrono::milliseconds::zero();
        opts.cancel_entries_on_stop = false;
        opts.missing_order_polls = 2;
        opts.overdue_fill_polls = 2;
        return opts;
    };

    // (a) Real active polled update (kPartiallyFilled 0.4) queued in mEvents
    // ahead of synthesized kExpired: both deliver in order and unstick pos.
    {
        PollStepper stepper;
        auto fdata = std::make_shared<FakeDataSource>();
        fdata->history = data->history;
        auto rvenue = std::make_shared<RecordingVenue>();
        rvenue->before_get_fills = [&] { stepper.BeforePoll(); };
        auto strat_owner = std::make_unique<GatedPosStrategy>(stepper);
        auto* strat = strat_owner.get();
        auto started_fut = strat->started.get_future();

        auto local_runner = std::make_unique<strategy::Runner>(
            fdata, rvenue, std::move(strat_owner), make_opts(),
            [] { return Hour(5); });
        std::thread run_thread([&] { ASSERT_OK(local_runner->Run()); });

        started_fut.wait();
        stepper.WaitEntered(1);
        fdata->Close(11);
        strat->WaitParkedInBar();

        // Poll 1 queues real kPartiallyFilled(0.4) + 0.4 fill.
        types::Fill f04 = FillAt("f-race-a", 6);
        f04.order_id = "order-1";
        f04.side = types::Side::kBuy;
        f04.quantity = D("0.4");
        types::OrderStatus s04;
        s04.order_id = "order-1";
        s04.symbol = kSymbol;
        s04.side = types::Side::kBuy;
        s04.quantity = D("1");
        s04.filled_quantity = D("0.4");
        s04.state = types::OrderState::kPartiallyFilled;
        rvenue->fills = {f04};
        rvenue->open_orders = {s04};
        stepper.AllowThroughAndWaitNext(1);

        // Polls 2 & 3 see kNotFound while PolledEvent #1 is still in mEvents.
        rvenue->open_orders.clear();
        stepper.AllowThroughAndWaitNext(3);

        stepper.ReleaseAll();
        strat->ReleaseBar();
        {
            std::unique_lock lk(strat->state_mu);
            strat->state_cv.wait(lk, [&] { return !strat->pos.Busy(); });
        }
        local_runner->Stop();
        run_thread.join();

        ASSERT_EQ(strat->statuses.size(), 2u);
        EXPECT_EQ(strat->statuses[0].state,
                  types::OrderState::kPartiallyFilled);
        EXPECT_EQ(strat->statuses[0].filled_quantity, D("0.4"));
        EXPECT_EQ(strat->statuses[1].state, types::OrderState::kExpired);
        EXPECT_EQ(strat->statuses[1].filled_quantity, D("0.4"));
        EXPECT_TRUE(strat->pos.Long());
        EXPECT_EQ(strat->pos.Held(), D("0.4"));
    }

    // (b) Pushed active update (0.3) superseding queued synthesized kExpired
    // does NOT drop an earlier queued real polled update (0.6) and drops stale
    // kExpired.
    {
        PollStepper stepper;
        auto fdata = std::make_shared<FakeDataSource>();
        fdata->history = data->history;
        auto rvenue = std::make_shared<RecordingVenue>();
        rvenue->pushes = true;
        rvenue->pushes_live_on_subscribe = false;
        rvenue->before_get_fills = [&] { stepper.BeforePoll(); };
        auto strat_owner = std::make_unique<GatedPosStrategy>(stepper);
        auto* strat = strat_owner.get();
        auto started_fut = strat->started.get_future();

        std::mutex turn_mu;
        std::condition_variable turn_cv;
        int turns = 0;
        auto local_runner = std::make_unique<strategy::Runner>(
            fdata, rvenue, std::move(strat_owner), make_opts(),
            [] { return Hour(5); });
        local_runner->SetLoopCallback([&] {
            std::lock_guard lk(turn_mu);
            ++turns;
            turn_cv.notify_all();
        });
        std::thread run_thread([&] { ASSERT_OK(local_runner->Run()); });

        started_fut.wait();
        stepper.WaitEntered(1);
        fdata->Close(11);
        strat->WaitParkedInBar();

        // 1) Queue pushed ExecutionEvent(0.3).
        types::Fill f03 = FillAt("f-b-03", 6);
        f03.order_id = "order-1";
        f03.side = types::Side::kBuy;
        f03.quantity = D("0.3");
        types::OrderStatus s03;
        s03.order_id = "order-1";
        s03.symbol = kSymbol;
        s03.side = types::Side::kBuy;
        s03.quantity = D("1");
        s03.filled_quantity = D("0.3");
        s03.state = types::OrderState::kPartiallyFilled;
        rvenue->Push(trading::ExecutionUpdate{.fill = f03, .order = s03});

        // 2) Queue PolledEvent #1 with real kPartiallyFilled(0.6).
        types::Fill f06 = FillAt("f-b-06", 6);
        f06.order_id = "order-1";
        f06.side = types::Side::kBuy;
        f06.quantity = D("0.3");
        types::OrderStatus s06 = s03;
        s06.filled_quantity = D("0.6");
        rvenue->fills = {f03, f06};
        rvenue->open_orders = {s06};
        stepper.AllowThroughAndWaitNext(1);

        // 3) Queue PolledEvent #3 with synthesized kExpired (2 kNotFound).
        rvenue->open_orders.clear();
        stepper.AllowThroughAndWaitNext(3);
        // Restore open_orders before releasing Poll 4 so no new kNotFound runs.
        rvenue->open_orders = {s06};

        int base_turns = 0;
        {
            std::lock_guard lk(turn_mu);
            base_turns = turns;
        }
        stepper.ReleaseAll();
        strat->ReleaseBar();
        {
            std::unique_lock lk(turn_mu);
            // Bar(11) + Execution(0.3) + Polled#1(0.6) + Polled#2 + Polled#3.
            turn_cv.wait(lk, [&] { return turns >= base_turns + 5; });
        }
        {
            std::lock_guard lk(strat->state_mu);
            ASSERT_EQ(strat->statuses.size(), 2u);
            EXPECT_EQ(strat->statuses[0].state,
                      types::OrderState::kPartiallyFilled);
            EXPECT_EQ(strat->statuses[0].filled_quantity, D("0.3"));
            EXPECT_EQ(strat->statuses[1].state,
                      types::OrderState::kPartiallyFilled);
            EXPECT_EQ(strat->statuses[1].filled_quantity, D("0.6"));
            EXPECT_TRUE(strat->pos.Busy());
        }

        // Remainder arrives via push -> completes cleanly to Held() == 1.0!
        types::Fill f04 = FillAt("f-b-04", 6);
        f04.order_id = "order-1";
        f04.side = types::Side::kBuy;
        f04.quantity = D("0.4");
        types::OrderStatus s10 = s03;
        s10.filled_quantity = D("1");
        s10.state = types::OrderState::kFilled;
        rvenue->Push(trading::ExecutionUpdate{.fill = f04, .order = s10});
        {
            std::unique_lock lk(strat->state_mu);
            strat->state_cv.wait(lk, [&] { return !strat->pos.Busy(); });
        }
        local_runner->Stop();
        run_thread.join();

        EXPECT_TRUE(strat->pos.Long());
        EXPECT_EQ(strat->pos.Held(), D("1"));
    }

    // (c) Pushed fill-less kFilled arriving ahead of EndOverdueFilled's
    // synthesized kExpired is ignored so kExpired still unsticks pos.
    {
        PollStepper stepper;
        auto fdata = std::make_shared<FakeDataSource>();
        fdata->history = data->history;
        auto rvenue = std::make_shared<RecordingVenue>();
        rvenue->ack_state = types::OrderState::kFilled;
        rvenue->pushes = true;
        rvenue->pushes_live_on_subscribe = false;
        rvenue->before_get_fills = [&] { stepper.BeforePoll(); };
        auto strat_owner = std::make_unique<GatedPosStrategy>(stepper);
        auto* strat = strat_owner.get();
        auto started_fut = strat->started.get_future();

        auto local_runner = std::make_unique<strategy::Runner>(
            fdata, rvenue, std::move(strat_owner), make_opts(),
            [] { return Hour(5); });
        std::thread run_thread([&] { ASSERT_OK(local_runner->Run()); });

        started_fut.wait();
        stepper.WaitEntered(1);
        fdata->Close(11);
        strat->WaitParkedInBar();

        // Push redundant fill-less kFilled ahead of EndOverdueFilled poll #2.
        types::OrderStatus s_filled;
        s_filled.order_id = "order-1";
        s_filled.symbol = kSymbol;
        s_filled.side = types::Side::kBuy;
        s_filled.quantity = D("1");
        s_filled.filled_quantity = D("1");
        s_filled.state = types::OrderState::kFilled;
        rvenue->Push(trading::ExecutionUpdate{.order = s_filled});

        stepper.AllowThroughAndWaitNext(2);
        stepper.ReleaseAll();
        strat->ReleaseBar();
        {
            std::unique_lock lk(strat->state_mu);
            strat->state_cv.wait(lk, [&] { return !strat->pos.Busy(); });
        }
        local_runner->Stop();
        run_thread.join();

        ASSERT_EQ(strat->statuses.size(), 1u);
        EXPECT_EQ(strat->statuses[0].state, types::OrderState::kExpired);
        EXPECT_EQ(strat->statuses[0].filled_quantity, D("0"));
        EXPECT_FALSE(strat->pos.Long());
    }

    // (d) Pushed full fill arriving ahead of EndOverdueFilled's synthesized
    // kExpired completes the order and suppresses contradictory kExpired.
    {
        PollStepper stepper;
        auto fdata = std::make_shared<FakeDataSource>();
        fdata->history = data->history;
        auto rvenue = std::make_shared<RecordingVenue>();
        rvenue->ack_state = types::OrderState::kFilled;
        rvenue->pushes = true;
        rvenue->pushes_live_on_subscribe = false;
        rvenue->before_get_fills = [&] { stepper.BeforePoll(); };
        auto strat_owner = std::make_unique<GatedPosStrategy>(stepper);
        auto* strat = strat_owner.get();
        auto started_fut = strat->started.get_future();

        std::mutex turn_mu;
        std::condition_variable turn_cv;
        int turns = 0;
        auto local_runner = std::make_unique<strategy::Runner>(
            fdata, rvenue, std::move(strat_owner), make_opts(),
            [] { return Hour(5); });
        local_runner->SetLoopCallback([&] {
            std::lock_guard lk(turn_mu);
            ++turns;
            turn_cv.notify_all();
        });
        std::thread run_thread([&] { ASSERT_OK(local_runner->Run()); });

        started_fut.wait();
        stepper.WaitEntered(1);
        fdata->Close(11);
        strat->WaitParkedInBar();

        types::Fill f_full = FillAt("f-d-full", 6);
        f_full.order_id = "order-1";
        f_full.side = types::Side::kBuy;
        f_full.quantity = D("1");
        types::OrderStatus s_filled;
        s_filled.order_id = "order-1";
        s_filled.symbol = kSymbol;
        s_filled.side = types::Side::kBuy;
        s_filled.quantity = D("1");
        s_filled.filled_quantity = D("1");
        s_filled.state = types::OrderState::kFilled;
        rvenue->Push(
            trading::ExecutionUpdate{.fill = f_full, .order = s_filled});

        stepper.AllowThroughAndWaitNext(2);
        int base_turns = 0;
        {
            std::lock_guard lk(turn_mu);
            base_turns = turns;
        }
        stepper.ReleaseAll();
        strat->ReleaseBar();
        {
            std::unique_lock lk(turn_mu);
            // Bar(11) + Execution(full) + Polled#2(suppressed).
            turn_cv.wait(lk, [&] { return turns >= base_turns + 3; });
        }
        local_runner->Stop();
        run_thread.join();

        EXPECT_FALSE(strat->pos.Busy());
        EXPECT_TRUE(strat->pos.Long());
        EXPECT_EQ(strat->pos.Held(), D("1"));
        EXPECT_TRUE(strat->statuses.empty());
    }
}

TEST_F(RunnerTest,
       UnansweredOrderHoldsEntriesAllowsClosersRecoversAndExpiresCleanly) {
    using kestrel::testing::D;
    using Level = strategy::LogContext::Level;

    // 1. Without [risk] (OrderTracker alone): immediate error alert, entry hold
    // blocks duplicate buy entries while allowing stops/exits/OCOs/cancels,
    // clamps unanswered_order_polls = 0 -> 1, alerts again on grace expiry,
    // releases hold, and delivers OnOrderUpdate(kExpired, order_id="").
    {
        class HoldProbeStrategy : public strategy::Strategy {
           public:
            std::string_view Name() const override { return "hold-probe"; }
            Requirements Needs() const override {
                Requirements r;
                r.symbols = {kSymbol};
                r.bar_timeframes = {Timeframe::kH1};
                return r;
            }
            void OnStart(strategy::Context& ctx) override {
                types::OrderRequest buy;
                buy.symbol = kSymbol;
                buy.side = types::Side::kBuy;
                buy.type = types::OrderType::kMarket;
                buy.quantity = D("1");
                first_res = ctx.Venue().PlaceOrder(buy);
            }
            void OnBar(strategy::Context& ctx, const types::Symbol&,
                       Timeframe, const types::Bar& bar) override {
                types::OrderRequest buy;
                buy.symbol = kSymbol;
                buy.side = types::Side::kBuy;
                buy.type = types::OrderType::kMarket;
                buy.quantity = D("1");
                if (bar.open_time == Hour(6)) {
                    dup_buy_res = ctx.Venue().PlaceOrder(buy);
                    types::OrderRequest stop_close = buy;
                    stop_close.side = types::Side::kSell;
                    stop_close.type = types::OrderType::kStop;
                    stop_close.stop_price = D("90");
                    stop_res = ctx.Venue().PlaceOrder(stop_close);
                    types::OcoRequest oco{kSymbol, types::Side::kSell, D("1"),
                                          D("120"), D("90")};
                    oco_res = ctx.Venue().PlaceOco(oco);
                    cancel_res = ctx.Venue().CancelOrder("order-1");
                } else if (bar.open_time == Hour(7)) {
                    after_expiry_res = ctx.Venue().PlaceOrder(buy);
                }
            }
            void OnOrderUpdate(strategy::Context&,
                               const types::OrderStatus& st) override {
                statuses.push_back(st);
            }
            types::Result<types::OrderAcknowledgement> first_res =
                types::OrderAcknowledgement{};
            types::Result<types::OrderAcknowledgement> dup_buy_res =
                types::OrderAcknowledgement{};
            types::Result<types::OrderAcknowledgement> stop_res =
                types::OrderAcknowledgement{};
            types::Result<types::OcoAcknowledgement> oco_res =
                types::OcoAcknowledgement{};
            types::Result<trading::CancelOutcome> cancel_res =
                trading::CancelOutcome::kCancelled;
            types::Result<types::OrderAcknowledgement> after_expiry_res =
                types::OrderAcknowledgement{};
            std::vector<types::OrderStatus> statuses;
        };

        std::vector<std::string> errors;
        options = strategy::RunnerOptions{};
        options.unanswered_order_polls = 0;  // clamped to 1
        options.log = strategy::LogContext(
            "", [&](Level lvl, std::string_view line) {
                if (lvl == Level::kError) {
                    errors.emplace_back(line);
                }
            });

        venue = std::make_shared<RecordingVenue>();
        venue->oco = true;
        venue->cancel_result = trading::CancelOutcome::kCancelled;
        venue->balances = {{"BTC", D("2"), D("2"), D("0")}};
        venue->reject_category = ErrorCategory::kTimeout;

        auto strat_owner = std::make_unique<HoldProbeStrategy>();
        auto* strat = strat_owner.get();
        runner = std::make_unique<strategy::Runner>(
            data, venue, std::move(strat_owner), options,
            [] { return Hour(5); });
        ASSERT_OK(runner->Begin());
        ASSERT_FALSE(strat->first_res);
        ASSERT_EQ(errors.size(), 1u);
        EXPECT_NE(errors[0].find("ended without an answer"), std::string::npos);

        // Before any poll runs, send Bar(6): duplicate buy is held, while
        // protective stop, closing OCO, and cancel all succeed!
        venue->reject_category.reset();
        data->Close(6);
        // Drain processes Bar(6) AND runs poll 1/1 -> grace-expires the hold!
        EXPECT_TRUE(runner->Drain());

        ASSERT_FALSE(strat->dup_buy_res);
        EXPECT_EQ(strat->dup_buy_res.error().category,
                  ErrorCategory::kRejected);
        ASSERT_OK(strat->stop_res);
        ASSERT_OK(strat->oco_res);
        ASSERT_OK(strat->cancel_res);

        // Poll 1/1 logged the grace-expiry error and delivered kExpired.
        ASSERT_GE(errors.size(), 2u);
        EXPECT_NE(errors.back().find("was not found on the venue after 1 poll"),
                  std::string::npos);
        ASSERT_EQ(strat->statuses.size(), 1u);
        EXPECT_TRUE(strat->statuses[0].order_id.empty());
        EXPECT_EQ(strat->statuses[0].state, types::OrderState::kExpired);

        // After grace expiry released the hold, Bar(7)'s buy succeeds!
        data->Close(7);
        EXPECT_TRUE(runner->Drain());
        ASSERT_OK(strat->after_expiry_res);
        runner->End();
    }

    // 2. Poll recovery (open kNew and closed kFilled) + RunRecorder TradeLog
    // + RiskGatedVenue shared hold release.
    {
        auto trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
        options = strategy::RunnerOptions{};
        options.unanswered_order_polls = 3;
        options.trade_log = trade_log;

        venue = std::make_shared<RecordingVenue>();
        venue->reject_category = ErrorCategory::kTimeout;
        trading::RiskLimits limits;
        limits.max_daily_loss = D("1000");
        auto gated = std::make_shared<trading::RiskGatedVenue>(
            venue, limits, [] { return Hour(5); });
        ASSERT_OK(gated->ResetDailyBaseline());

        strategy::BreakoutParams bp;
        bp.symbol = kSymbol;
        bp.quantity = D("1");
        bp.timeframe = Timeframe::kH1;
        auto bo_owner = std::make_unique<strategy::Breakout>(bp);
        auto* bo = bo_owner.get();

        // Seed NR4 bars so Bar(4) arms an entry stop @ 13.01 (stop 10.98).
        data->history.clear();
        const std::array<std::array<const char*, 4>, 4> warmup = {{
            {"12", "14", "10", "12"},
            {"12", "13", "10", "12"},
            {"12", "15", "10", "12"},
            {"12", "14", "10", "12"},
        }};
        for (int i = 0; i < 4; ++i) {
            types::Bar b;
            b.open_time = Hour(i);
            b.open = D(warmup[i][0]);
            b.high = D(warmup[i][1]);
            b.low = D(warmup[i][2]);
            b.close = D(warmup[i][3]);
            data->history.push_back(b);
        }

        runner = std::make_unique<strategy::Runner>(
            data, gated, std::move(bo_owner), options, [] { return Hour(5); });
        ASSERT_OK(runner->Begin());

        types::Bar nr4;
        nr4.open_time = Hour(4);
        nr4.open = D("12");
        nr4.high = D("13");
        nr4.low = D("11");
        nr4.close = D("12");
        data->bar_callback(kSymbol, Timeframe::kH1, nr4);
        EXPECT_TRUE(runner->Drain());  // poll 1/3: not found yet
        EXPECT_TRUE(bo->BusyWithOrders());
        EXPECT_TRUE(gated->IsEntryHeld(kSymbol));
        venue->reject_category.reset();

        // Poll 2/3: order appears open on the venue -> claimed, recorded,
        // RiskGatedVenue hold released, Breakout adopts "rec-stop-1"!
        types::OrderStatus open_st;
        open_st.order_id = "rec-stop-1";
        open_st.symbol = kSymbol;
        open_st.side = types::Side::kBuy;
        open_st.type = types::OrderType::kStop;
        open_st.quantity = D("1");
        open_st.stop_price = D("13.01");
        open_st.state = types::OrderState::kNew;
        open_st.created_time = Hour(5);
        venue->open_orders = {open_st};
        venue->order_states["rec-stop-1"] = open_st;

        EXPECT_TRUE(runner->Drain());
        EXPECT_FALSE(bo->BusyWithOrders());
        EXPECT_FALSE(gated->IsEntryHeld(kSymbol));
        ASSERT_EQ(trade_log->orders.size(), 1u);
        EXPECT_EQ(trade_log->orders[0].order_id, "rec-stop-1");

        // Now "rec-stop-1" fills -> Breakout places protective stop @ 10.98!
        venue->open_orders.clear();
        open_st.state = types::OrderState::kFilled;
        open_st.filled_quantity = D("1");
        venue->order_states["rec-stop-1"] = open_st;
        types::Fill entry_fill = FillAt("f-rec-1", 5);
        entry_fill.order_id = "rec-stop-1";
        entry_fill.side = types::Side::kBuy;
        entry_fill.quantity = D("1");
        entry_fill.price = D("13.01");
        venue->fills = {entry_fill};

        EXPECT_TRUE(runner->Drain());
        ASSERT_EQ(venue->orders.size(), 1u);
        EXPECT_EQ(venue->orders[0].side, types::Side::kSell);
        EXPECT_EQ(venue->orders[0].type, types::OrderType::kStop);
        EXPECT_EQ(venue->orders[0].stop_price, D("10.98"));
        runner->End();
    }
}

TEST_F(RunnerTest,
       SchwabUnansweredEntryClaimsVeryLateFillAfterGraceExpiryAndArmsStop) {
    using kestrel::testing::D;
    using kestrel::testing::RoutedHttp;

    const auto dir = std::filesystem::temp_directory_path() /
                     "kestrel-runner-schwab-late-fill";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const config::SchwabTokenStore store(dir / "tokens.json");
    const auto t0 = *types::ParseIso8601("2026-11-05T15:00:00Z");
    const auto wall_now = types::Now();
    ASSERT_OK(store.Save({"acc", "ref", wall_now + std::chrono::hours(120),
                          wall_now + std::chrono::hours(240)}));

    class ScriptedSchwabHttp : public net::HttpClient {
       public:
        std::atomic<int> phase{0};
        std::atomic<int> post_count{0};
        std::mutex mu;
        std::vector<std::string> post_bodies;
        std::string filled_orders;
        std::string ord_987654;
        std::string ord_987655;
        std::string stop_working;

        types::Result<net::HttpResponse> Send(
            const net::HttpRequest& r) override {
            if (r.url.ends_with("/accounts/accountNumbers")) {
                return net::HttpResponse{
                    200, R"([{"accountNumber":"1","hashValue":"H1"}])", {}};
            }
            if (r.url.ends_with("/accounts/H1")) {
                return net::HttpResponse{
                    200, R"({"securitiesAccount":{"positions":[]}})", {}};
            }
            if (r.url.find("/transactions") != std::string::npos) {
                return net::HttpResponse{200, "[]", {}};
            }
            if (r.url.find("/orders/987654") != std::string::npos) {
                return net::HttpResponse{200, ord_987654, {}};
            }
            if (r.url.find("/orders/987655") != std::string::npos) {
                return net::HttpResponse{200, ord_987655, {}};
            }
            if (r.method == net::HttpMethod::kPost &&
                r.url.find("/accounts/H1/orders") != std::string::npos) {
                {
                    std::lock_guard lk(mu);
                    post_bodies.push_back(r.body);
                }
                const int n = ++post_count;
                if (n == 1) {
                    return types::MakeError(ErrorCategory::kTimeout, "timeout");
                }
                return net::HttpResponse{
                    201,
                    "",
                    {{"Location",
                      "https://api.test/trader/v1/accounts/H1/orders/987700"}}};
            }
            if (r.url.find("/accounts/H1/orders") != std::string::npos) {
                if (phase.load() == 0) {
                    return net::HttpResponse{200, "[]", {}};
                }
                if (post_count.load() >= 2) {
                    return net::HttpResponse{200, stop_working, {}};
                }
                return net::HttpResponse{200, filled_orders, {}};
            }
            return types::MakeError(ErrorCategory::kInternal,
                                    "unexpected url " + r.url);
        }
    };

    auto http = std::make_shared<ScriptedSchwabHttp>();
    http->filled_orders = R"([
      {
        "orderId": 987654,
        "status": "FILLED",
        "orderType": "STOP",
        "duration": "GOOD_TILL_CANCEL",
        "quantity": 10,
        "filledQuantity": 10,
        "stopPrice": 13.01,
        "enteredTime": "2026-11-05T15:00:01+0000",
        "orderLegCollection": [{
          "legId": 1,
          "instruction": "BUY",
          "quantity": 10,
          "instrument": {"symbol": "AAPL", "assetType": "EQUITY"}
        }],
        "orderActivityCollection": [{
          "activityId": 501,
          "activityType": "EXECUTION",
          "executionType": "FILL",
          "executionLegs": [{
            "legId": 1, "quantity": 10, "price": 13.01,
            "time": "2026-11-05T15:00:05+0000"
          }]
        }]
      },
      {
        "orderId": 987655,
        "status": "FILLED",
        "orderType": "STOP",
        "duration": "GOOD_TILL_CANCEL",
        "quantity": 10,
        "filledQuantity": 10,
        "stopPrice": 13.01,
        "enteredTime": "2026-11-05T15:00:02+0000",
        "orderLegCollection": [{
          "legId": 1,
          "instruction": "BUY",
          "quantity": 10,
          "instrument": {"symbol": "AAPL", "assetType": "EQUITY"}
        }],
        "orderActivityCollection": [{
          "activityId": 502,
          "activityType": "EXECUTION",
          "executionType": "FILL",
          "executionLegs": [{
            "legId": 1, "quantity": 10, "price": 13.01,
            "time": "2026-11-05T15:00:06+0000"
          }]
        }]
      }
    ])";
    http->ord_987654 = R"({
        "orderId": 987654,
        "status": "FILLED",
        "orderType": "STOP",
        "duration": "GOOD_TILL_CANCEL",
        "quantity": 10,
        "filledQuantity": 10,
        "stopPrice": 13.01,
        "enteredTime": "2026-11-05T15:00:01+0000",
        "orderLegCollection": [{
          "legId": 1,
          "instruction": "BUY",
          "quantity": 10,
          "instrument": {"symbol": "AAPL", "assetType": "EQUITY"}
        }]
    })";
    http->ord_987655 = R"({
        "orderId": 987655,
        "status": "FILLED",
        "orderType": "STOP",
        "duration": "GOOD_TILL_CANCEL",
        "quantity": 10,
        "filledQuantity": 10,
        "stopPrice": 13.01,
        "enteredTime": "2026-11-05T15:00:02+0000",
        "orderLegCollection": [{
          "legId": 1,
          "instruction": "BUY",
          "quantity": 10,
          "instrument": {"symbol": "AAPL", "assetType": "EQUITY"}
        }]
    })";
    http->stop_working = R"([{
        "orderId": 987700,
        "status": "AWAITING_STOP_CONDITION",
        "orderType": "STOP",
        "duration": "GOOD_TILL_CANCEL",
        "quantity": 10,
        "filledQuantity": 0,
        "stopPrice": 10.98,
        "enteredTime": "2026-11-05T15:00:10+0000",
        "orderLegCollection": [{
          "legId": 1,
          "instruction": "SELL",
          "quantity": 10,
          "instrument": {"symbol": "AAPL", "assetType": "EQUITY"}
        }]
    }])";

    auto auth = std::make_shared<data::SchwabAuth>(
        config::SchwabCredentials{"k", "s"}, store,
        std::make_shared<RoutedHttp>(), "https://127.0.0.1:8182");
    ASSERT_OK(auth->Load());

    class EquityData : public FakeDataSource {
       public:
        types::Result<types::SymbolInfo> GetSymbolInfo(
            const types::Symbol& sym) override {
            return types::SymbolInfo{sym, D("0.01"), D("1"), D("1"), D("0")};
        }
    };
    auto eq_data = std::make_shared<EquityData>();
    const std::array<std::array<const char*, 4>, 4> warmup = {{
        {"12", "14", "10", "12"},
        {"12", "13", "10", "12"},
        {"12", "15", "10", "12"},
        {"12", "14", "10", "12"},
    }};
    for (int i = 0; i < 4; ++i) {
        types::Bar b;
        b.open_time = t0 - std::chrono::hours(5 - i);
        b.open = D(warmup[i][0]);
        b.high = D(warmup[i][1]);
        b.low = D(warmup[i][2]);
        b.close = D(warmup[i][3]);
        eq_data->bars_by_symbol[{"AAPL", Timeframe::kH1}].push_back(b);
    }

    types::Timestamp sim_now = t0;
    trading::SchwabTradingVenue::Options sopts;
    sopts.base_url = "https://api.test/trader/v1";
    sopts.symbols = {"AAPL"};
    sopts.orders_per_second = 1000;
    sopts.order_burst = 1000;
    sopts.clock = [&sim_now] { return sim_now; };
    sopts.sleeper = [](std::chrono::milliseconds) {};
    auto schwab = std::make_shared<trading::SchwabTradingVenue>(
        std::make_shared<data::SchwabApi>(
            auth, http, data::SchwabApi::Options{1000, 1000}),
        eq_data, sopts);

    trading::RiskLimits limits;
    limits.max_daily_loss = D("500");
    auto gated = std::make_shared<trading::RiskGatedVenue>(
        schwab, limits, [&sim_now] { return sim_now; });
    ASSERT_OK(gated->ResetDailyBaseline());

    std::vector<std::string> errors;
    options = strategy::RunnerOptions{};
    options.unanswered_order_polls = 2;
    options.log = strategy::LogContext(
        "", [&](strategy::LogContext::Level lvl, std::string_view line) {
            if (lvl == strategy::LogContext::Level::kError) {
                errors.emplace_back(line);
            }
        });

    strategy::BreakoutParams bp;
    bp.symbol = "AAPL";
    bp.quantity = D("10");
    bp.timeframe = Timeframe::kH1;
    auto bo_owner = std::make_unique<strategy::Breakout>(bp);
    auto* bo = bo_owner.get();

    runner = std::make_unique<strategy::Runner>(
        eq_data, gated, std::move(bo_owner), options,
        [&sim_now] { return sim_now; });
    ASSERT_OK(runner->Begin());

    types::Bar nr4;
    nr4.open_time = t0 - std::chrono::hours(1);
    nr4.open = D("12");
    nr4.high = D("13");
    nr4.low = D("11");
    nr4.close = D("12");
    eq_data->bar_callback("AAPL", Timeframe::kH1, nr4);
    EXPECT_TRUE(runner->Drain());  // poll 1/2
    EXPECT_TRUE(bo->BusyWithOrders());
    EXPECT_TRUE(gated->IsEntryHeld("AAPL"));

    // Poll 2/2: still empty -> grace period expires, logs error, releases hold,
    // and Breakout returns to flat while remembering mLateEntry!
    EXPECT_TRUE(runner->Drain());
    EXPECT_FALSE(bo->BusyWithOrders());
    EXPECT_FALSE(gated->IsEntryHeld("AAPL"));
    EXPECT_GE(errors.size(), 2u);

    // Poll 3 (AFTER grace expiry!): Schwab finally shows order 987654 FILLED
    // (plus an identical manual duplicate 987655). OwnedOrders claims 987654
    // 1-for-1 (not 987655!), Runner delivers OnFill to Breakout, and Breakout
    // adopts the trade + places protective sell-stop @ 10.98 (order 987700)!
    sim_now += std::chrono::seconds(10);
    http->phase.store(1);

    const std::size_t errors_before_late_fill = errors.size();
    EXPECT_TRUE(runner->Drain());
    EXPECT_EQ(errors.size(), errors_before_late_fill);
    const auto held = bo->HeldPositions();
    ASSERT_TRUE(held.has_value());
    EXPECT_EQ(held->at("AAPL"), D("10"));  // only 987654 counted, not 987655!
    EXPECT_EQ(http->post_count.load(), 2);
    {
        std::lock_guard lk(http->mu);
        ASSERT_EQ(http->post_bodies.size(), 2u);
        EXPECT_NE(http->post_bodies[1].find("10.98"), std::string::npos);
        EXPECT_NE(http->post_bodies[1].find("\"SELL\""), std::string::npos);
    }

    runner->End();
    std::filesystem::remove_all(dir);
}

TEST_F(RunnerTest,
       SpotBookStrategiesReserveCashAcrossUnansweredBuysAndRetryExpiredSignal) {
    using kestrel::testing::D;

    // TrendEnsemble across 2 symbols with $100 cash: when A/USD's buy fails
    // with kTimeout, Enter() still deducts A/USD's notional from *cash so B/USD
    // cannot spend the entire $100; and when A/USD's unanswered buy later
    // grace-expires unfilled, traded_long was NOT committed so the next bar
    // retries buying A/USD!
    auto fdata = std::make_shared<FakeDataSource>();
    for (const char* sym : {"A/USD", "B/USD"}) {
        for (int d = 1; d <= 10; ++d) {
            types::Bar b;
            b.open_time = types::FromEpochSeconds(std::int64_t{d} * 86400);
            const types::Decimal p =
                types::Decimal::FromInt(10 + d);  // rising uptrend
            b.open = b.high = b.low = b.close = p;
            fdata->bars_by_symbol[{sym, Timeframe::kD1}].push_back(b);
        }
    }

    strategy::TrendEnsembleParams tp;
    tp.symbols = {"A/USD", "B/USD"};
    tp.timeframe = Timeframe::kD1;
    tp.lookbacks = {2};
    tp.vol_bars = 3;
    tp.target_vol = D("10");
    tp.max_weight = D("1");
    tp.invest_fraction = D("1");
    auto te_owner = std::make_unique<strategy::TrendEnsemble>(tp);

    options = strategy::RunnerOptions{};
    options.unanswered_order_polls = 1;
    venue = std::make_shared<RecordingVenue>();
    venue->balances = {{"USD", D("100"), D("100"), D("0")}};

    // Fail ONLY the first PlaceOrder (A/USD) with kTimeout, let B/USD succeed!
    int call_no = 0;
    class FirstTimeoutVenue : public RecordingVenue {
       public:
        int* counter = nullptr;
        types::Result<types::OrderAcknowledgement> PlaceOrder(
            const types::OrderRequest& req) override {
            if (counter && ++(*counter) == 1) {
                return types::MakeError(ErrorCategory::kTimeout, "timeout");
            }
            return RecordingVenue::PlaceOrder(req);
        }
    };
    auto tvenue = std::make_shared<FirstTimeoutVenue>();
    tvenue->counter = &call_no;
    tvenue->balances = {{"USD", D("100"), D("100"), D("0")}};
    tvenue->ack_state = types::OrderState::kFilled;

    runner = std::make_unique<strategy::Runner>(
        fdata, tvenue, std::move(te_owner), options,
        [] { return types::FromEpochSeconds(std::int64_t{11} * 86400); });
    ASSERT_OK(runner->Begin());

    // Day 11 closes at 22 on both A/USD and B/USD (target = $50 each):
    // A/USD tries to buy ~2.272 units (~$49.984) and times out -> cash drops to
    // ~$50.016, so B/USD buys <= $50 (not > $50)!
    for (const char* sym : {"A/USD", "B/USD"}) {
        types::Bar b;
        b.open_time = types::FromEpochSeconds(std::int64_t{11} * 86400);
        b.open = b.high = b.low = b.close = D("22");
        fdata->bars_by_symbol[{sym, Timeframe::kD1}].push_back(b);
        fdata->bar_callback(sym, Timeframe::kD1, b);
    }
    // Deliver B/USD's fill so B/USD finishes while A/USD grace-expires on
    // poll 1.
    types::Fill b_fill;
    b_fill.fill_id = "f-b-1";
    b_fill.order_id = "order-1";
    b_fill.symbol = "B/USD";
    b_fill.side = types::Side::kBuy;
    b_fill.quantity = D("2.249");
    b_fill.price = D("22");
    b_fill.time = types::FromEpochSeconds(std::int64_t{11} * 86400 + 1);
    tvenue->fills = {b_fill};
    EXPECT_TRUE(runner->Drain());

    ASSERT_EQ(tvenue->orders.size(), 1u);
    EXPECT_EQ(tvenue->orders[0].symbol, "B/USD");
    EXPECT_LE(tvenue->orders[0].quantity * D("22"), D("50"));

    // Day 12 closes at 22 (flat price -> within rebalance_threshold, so ONLY a
    // symbol whose traded_long was NOT committed trades!): A/USD retries!
    tvenue->balances = {{"USD", D("50"), D("50"), D("0")}};
    for (const char* sym : {"A/USD", "B/USD"}) {
        types::Bar b;
        b.open_time = types::FromEpochSeconds(std::int64_t{12} * 86400);
        b.open = b.high = b.low = b.close = D("22");
        fdata->bars_by_symbol[{sym, Timeframe::kD1}].push_back(b);
        fdata->bar_callback(sym, Timeframe::kD1, b);
    }
    EXPECT_TRUE(runner->Drain());
    ASSERT_EQ(tvenue->orders.size(), 2u);
    EXPECT_EQ(tvenue->orders[1].symbol, "A/USD");
    runner->End();
}

TEST_F(RunnerTest,
       SpotBookReconcileUnderRunnerAndRiskGateReleasesHoldWithoutFalseExpiry) {
    using kestrel::testing::D;
    using kestrel::testing::RoutedHttp;

    const auto dir = std::filesystem::temp_directory_path() /
                     "kestrel-runner-spotbook-schwab-reconcile";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const config::SchwabTokenStore store(dir / "tokens.json");
    const auto t0 = *types::ParseIso8601("2026-11-05T15:00:00Z");
    const auto wall_now = types::Now();
    ASSERT_OK(store.Save({"acc", "ref", wall_now + std::chrono::hours(24),
                          wall_now + std::chrono::hours(120)}));

    class ReconcileSchwabHttp : public net::HttpClient {
       public:
        std::atomic<int> phase{0};
        std::atomic<int> post_count{0};

        types::Result<net::HttpResponse> Send(
            const net::HttpRequest& r) override {
            if (r.url.ends_with("/accounts/accountNumbers")) {
                return net::HttpResponse{
                    200, R"([{"accountNumber":"1","hashValue":"H1"}])", {}};
            }
            if (r.url.ends_with("/accounts/H1")) {
                return net::HttpResponse{
                    200,
                    R"({"securitiesAccount":{"type":"CASH","positions":[],)"
                    R"("currentBalances":{"cashBalance":5000}}})",
                    {}};
            }
            if (r.url.find("/transactions") != std::string::npos) {
                return net::HttpResponse{200, "[]", {}};
            }
            if (r.url.find("/orders/9102") != std::string::npos) {
                return net::HttpResponse{200, R"({
                    "orderId": 9102,
                    "status": "WORKING",
                    "orderType": "MARKET",
                    "duration": "DAY",
                    "quantity": 10,
                    "filledQuantity": 0,
                    "enteredTime": "2026-11-05T16:00:00+0000",
                    "orderLegCollection": [{
                      "legId": 1,
                      "instruction": "BUY",
                      "quantity": 10,
                      "instrument": {"symbol": "AAPL", "assetType": "EQUITY"}
                    }]
                })", {}};
            }
            if (r.method == net::HttpMethod::kPost) {
                const int n = ++post_count;
                if (n == 1) {
                    return types::MakeError(ErrorCategory::kTimeout,
                                            "post timed out");
                }
                return net::HttpResponse{
                    201,
                    "",
                    {{"Location",
                      "https://api.test/trader/v1/accounts/H1/orders/9102"}}};
            }
            if (phase.load() == 0) {
                return net::HttpResponse{200, "[]", {}};
            }
            return net::HttpResponse{200, R"([{
                "orderId": 9101,
                "status": "CANCELED",
                "orderType": "MARKET",
                "duration": "DAY",
                "quantity": 10,
                "filledQuantity": 0,
                "enteredTime": "2026-11-05T15:00:01+0000",
                "orderLegCollection": [{
                  "legId": 1,
                  "instruction": "BUY",
                  "quantity": 10,
                  "instrument": {"symbol": "AAPL", "assetType": "EQUITY"}
                }]
            }])", {}};
        }
    };
    auto http = std::make_shared<ReconcileSchwabHttp>();
    auto auth = std::make_shared<data::SchwabAuth>(
        config::SchwabCredentials{"k", "s"}, store,
        std::make_shared<RoutedHttp>(), "https://127.0.0.1:8182");
    ASSERT_OK(auth->Load());

    class EquityData : public FakeDataSource {
       public:
        types::Result<types::SymbolInfo> GetSymbolInfo(
            const types::Symbol& sym) override {
            return types::SymbolInfo{sym, D("0.01"), D("1"), D("1"), D("0")};
        }
    };
    auto eq_data = std::make_shared<EquityData>();

    types::Timestamp sim_now = t0;
    trading::SchwabTradingVenue::Options sopts;
    sopts.base_url = "https://api.test/trader/v1";
    sopts.symbols = {"AAPL"};
    sopts.orders_per_second = 1000;
    sopts.order_burst = 1000;
    sopts.clock = [&sim_now] { return sim_now; };
    sopts.sleeper = [](std::chrono::milliseconds) {};
    auto schwab = std::make_shared<trading::SchwabTradingVenue>(
        std::make_shared<data::SchwabApi>(
            auth, http, data::SchwabApi::Options{1000, 1000}),
        eq_data, sopts);

    trading::RiskLimits limits;
    limits.max_daily_loss = D("500");
    auto gated = std::make_shared<trading::RiskGatedVenue>(
        schwab, limits, [&sim_now] { return sim_now; });
    ASSERT_OK(gated->ResetDailyBaseline());

    class SpotBookProbe : public strategy::Strategy {
       public:
        std::string_view Name() const override { return "spot_probe"; }
        Requirements Needs() const override {
            return {{"AAPL"}, {Timeframe::kH1}, false};
        }
        void OnBar(strategy::Context& ctx, const types::Symbol&,
                   Timeframe, const types::Bar&) override {
            book.Reconcile(ctx);
            if (!book.OrdersOut()) {
                last_entered = book.Place(ctx, "AAPL", types::Side::kBuy,
                                          D("10"))
                                   .has_value();
            }
        }
        void OnFill(strategy::Context&, const types::Fill& fill) override {
            book.OnFill(fill);
        }
        void OnOrderUpdate(strategy::Context&,
                           const types::OrderStatus& st) override {
            (void)book.OnOrderUpdate(st);
        }

        strategy::SpotBook book{{"AAPL"}, Timeframe::kH1, "USD"};
        bool last_entered = false;
    };

    std::vector<std::string> errors;
    options = strategy::RunnerOptions{};
    options.unanswered_order_polls = 2;
    options.log = strategy::LogContext(
        "", [&](strategy::LogContext::Level lvl, std::string_view line) {
            if (lvl == strategy::LogContext::Level::kError) {
                errors.emplace_back(line);
            }
        });

    auto probe_owner = std::make_unique<SpotBookProbe>();
    auto* probe = probe_owner.get();
    runner = std::make_unique<strategy::Runner>(
        eq_data, gated, std::move(probe_owner), options,
        [&sim_now] { return sim_now; });
    ASSERT_OK(runner->Begin());

    // Bar 1: Enter() times out -> unanswered order held on both OrderTracker
    // and RiskGatedVenue, and SpotBook::OrdersOut() is true.
    types::Bar b1;
    b1.open_time = t0;
    b1.open = b1.high = b1.low = b1.close = D("100");
    eq_data->bar_callback("AAPL", Timeframe::kH1, b1);
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(probe->book.OrdersOut());
    EXPECT_TRUE(gated->IsEntryHeld("AAPL"));
    EXPECT_EQ(errors.size(), 1u);  // initial unanswered alert only

    // Order 9101 is now CANCELED on Schwab. Bar 2 arrives and runs OnBar BEFORE
    // FetchOrders(): SpotBook::Reconcile() calls LookupPendingPlacement, which
    // must claim 9101 in OrderTracker/OwnedOrders and immediately release the
    // hold in both OrderTracker and RiskGatedVenue so same-bar Enter() works!
    http->phase.store(1);
    sim_now += std::chrono::hours(1);
    types::Bar b2;
    b2.open_time = sim_now;
    b2.open = b2.high = b2.low = b2.close = D("100");
    eq_data->bar_callback("AAPL", Timeframe::kH1, b2);
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(probe->last_entered);
    EXPECT_EQ(http->post_count.load(), 2);
    EXPECT_FALSE(gated->IsEntryHeld("AAPL"));

    // Subsequent polls must NOT emit a false "was not found after N polls"
    // error because OrderTracker already reconciled placement 1!
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(runner->Drain());
    }
    EXPECT_EQ(errors.size(), 1u);

    runner->End();
    std::filesystem::remove_all(dir);
}

TEST_F(RunnerTest,
       UnansweredPollRollbackAndMultipleHoldReleasesKeepGateInSync) {
    using kestrel::testing::D;

    class ThrowOnLookupVenue : public RecordingVenue {
       public:
        bool throw_on_b = false;
        std::map<types::Symbol, types::OrderStatus> pending_found;

        types::Result<trading::PendingLookupResult> LookupPendingPlacement(
            const trading::PendingPlacement& pending) override {
            if (throw_on_b && pending.symbol == "B/USD") {
                throw std::runtime_error("transient poll failure");
            }
            trading::PendingLookupResult out;
            if (auto it = pending_found.find(pending.symbol);
                it != pending_found.end()) {
                out.found.push_back(it->second);
            }
            return out;
        }
    };

    auto fdata = std::make_shared<FakeDataSource>();
    auto tvenue = std::make_shared<ThrowOnLookupVenue>();
    tvenue->pushes = true;
    tvenue->balances = {{"USD", D("10000"), D("10000"), D("0")}};

    trading::RiskLimits limits;
    limits.max_daily_loss = D("1000");
    auto gated = std::make_shared<trading::RiskGatedVenue>(tvenue, limits);
    gated->NoteReferencePrice("A/USD", D("100"));
    gated->NoteReferencePrice("B/USD", D("100"));
    ASSERT_OK(gated->ResetDailyBaseline());

    strategy::Context* saved_ctx = nullptr;
    class HoldProbe : public strategy::Strategy {
       public:
        explicit HoldProbe(strategy::Context*& out) : ctx_out(out) {}
        std::string_view Name() const override { return "hold_probe"; }
        Requirements Needs() const override {
            return {{"A/USD", "B/USD"}, {Timeframe::kM1}, false};
        }
        void OnStart(strategy::Context& ctx) override { ctx_out = &ctx; }
        strategy::Context*& ctx_out;
    };

    options = strategy::RunnerOptions{};
    options.unanswered_order_polls = 3;
    runner = std::make_unique<strategy::Runner>(
        fdata, gated, std::make_unique<HoldProbe>(saved_ctx), options);
    ASSERT_OK(runner->Begin());
    ASSERT_NE(saved_ctx, nullptr);

    // 1. Place unanswered buys on both A/USD and B/USD.
    tvenue->reject_category = ErrorCategory::kTimeout;
    types::OrderRequest req_a;
    req_a.symbol = "A/USD";
    req_a.side = types::Side::kBuy;
    req_a.type = types::OrderType::kLimit;
    req_a.quantity = D("1");
    req_a.limit_price = D("100");
    EXPECT_FALSE(saved_ctx->Venue().PlaceOrder(req_a));

    types::OrderRequest req_b = req_a;
    req_b.symbol = "B/USD";
    EXPECT_FALSE(saved_ctx->Venue().PlaceOrder(req_b));
    tvenue->reject_category.reset();
    EXPECT_TRUE(gated->IsEntryHeld("A/USD"));
    EXPECT_TRUE(gated->IsEntryHeld("B/USD"));

    // Prepare active found statuses for both, but make B/USD throw during
    // FetchOrders() AFTER A/USD's ResolveUnanswered already ran!
    types::OrderStatus st_a;
    st_a.order_id = "ord-a1";
    st_a.symbol = "A/USD";
    st_a.side = types::Side::kBuy;
    st_a.type = types::OrderType::kLimit;
    st_a.quantity = D("1");
    st_a.limit_price = D("100");
    st_a.state = types::OrderState::kNew;
    tvenue->pending_found["A/USD"] = st_a;
    tvenue->order_states["ord-a1"] = st_a;

    types::OrderStatus st_b = st_a;
    st_b.order_id = "ord-b1";
    st_b.symbol = "B/USD";
    tvenue->pending_found["B/USD"] = st_b;
    tvenue->order_states["ord-b1"] = st_b;

    tvenue->throw_on_b = true;
    EXPECT_THROW((void)runner->Drain(), std::runtime_error);
    // RollbackPolled restored A/USD's unanswered entry, so the next Drain()
    // resolves BOTH A/USD and B/USD and releases both holds!
    tvenue->throw_on_b = false;
    EXPECT_TRUE(runner->Drain());
    EXPECT_FALSE(gated->IsEntryHeld("A/USD"));
    EXPECT_FALSE(gated->IsEntryHeld("B/USD"));

    // 2. Coexisting holds on A/USD: unanswered buy partially fills via pushed
    // execution (deferring hold #1 to mHoldReleaseOnClose), then an unanswered
    // closing sell adds hold #2, and pushed updates resolve both!
    tvenue->pending_found.clear();
    tvenue->reject_category = ErrorCategory::kTimeout;
    EXPECT_FALSE(saved_ctx->Venue().PlaceOrder(req_a));  // hold #1 on A/USD
    tvenue->reject_category.reset();
    EXPECT_TRUE(gated->IsEntryHeld("A/USD"));

    types::Fill part_fill;
    part_fill.fill_id = "f-part-1";
    part_fill.order_id = "ord-a2";
    part_fill.symbol = "A/USD";
    part_fill.side = types::Side::kBuy;
    part_fill.quantity = D("0.4");
    part_fill.price = D("100");
    part_fill.time = types::Now();
    tvenue->pushed(trading::ExecutionUpdate{.fill = part_fill});
    EXPECT_TRUE(runner->Drain());
    EXPECT_TRUE(gated->IsEntryHeld("A/USD"));  // waiting for remainder/close

    // Closing sell of the 0.4 held is allowed, and also times out -> hold #2!
    tvenue->reject_category = ErrorCategory::kTimeout;
    types::OrderRequest close_sell;
    close_sell.symbol = "A/USD";
    close_sell.side = types::Side::kSell;
    close_sell.type = types::OrderType::kMarket;
    close_sell.quantity = D("0.4");
    EXPECT_FALSE(saved_ctx->Venue().PlaceOrder(close_sell));
    tvenue->reject_category.reset();

    // Push terminal updates for both ord-a2 (cancelled after 0.4) and ord-a3
    // (the closing sell filled) -> both holds release cleanly!
    types::OrderStatus a2_closed = st_a;
    a2_closed.order_id = "ord-a2";
    a2_closed.filled_quantity = D("0.4");
    a2_closed.state = types::OrderState::kCancelled;
    tvenue->pushed(trading::ExecutionUpdate{.order = a2_closed});

    types::OrderStatus a3_filled;
    a3_filled.order_id = "ord-a3";
    a3_filled.symbol = "A/USD";
    a3_filled.side = types::Side::kSell;
    a3_filled.type = types::OrderType::kMarket;
    a3_filled.quantity = D("0.4");
    a3_filled.filled_quantity = D("0.4");
    a3_filled.state = types::OrderState::kFilled;
    tvenue->pushed(trading::ExecutionUpdate{.order = a3_filled});

    EXPECT_TRUE(runner->Drain());
    EXPECT_FALSE(gated->IsEntryHeld("A/USD"));
    EXPECT_TRUE(saved_ctx->Venue().PlaceOrder(req_a).has_value());

    runner->End();
}

TEST_F(RunnerTest,
       DerivesShortAllowanceFromWrappedVenueAndSurfacesBalanceReadFailure) {
    using kestrel::testing::D;

    strategy::Context* saved_ctx = nullptr;
    class CtxCapture : public strategy::Strategy {
       public:
        explicit CtxCapture(strategy::Context*& out) : ctx_out(out) {}
        std::string_view Name() const override { return "ctx_capture"; }
        Requirements Needs() const override {
            return {{kSymbol}, {Timeframe::kM1}, false};
        }
        void OnStart(strategy::Context& ctx) override { ctx_out = &ctx; }
        strategy::Context*& ctx_out;
    };

    // 1. Pre-wrapped RiskGatedVenue with shorts = true (and no options.risk):
    // OrderTracker derives mAllowShort = true, so a base balance in
    // GetBalances() with empty GetPositions() does NOT let a short-opening sell
    // bypass OrderTracker::CheckEntryHold!
    {
        auto fdata = std::make_shared<FakeDataSource>();
        auto rvenue = std::make_shared<RecordingVenue>();
        rvenue->balances = {{"BTC", D("1"), D("1"), D("0")},
                            {"USD", D("10000"), D("10000"), D("0")}};
        trading::RiskLimits limits;
        limits.shorts = true;
        auto pre_gated = std::make_shared<trading::RiskGatedVenue>(rvenue,
                                                                   limits);

        options = strategy::RunnerOptions{};  // options.risk left unset!
        runner = std::make_unique<strategy::Runner>(
            fdata, pre_gated, std::make_unique<CtxCapture>(saved_ctx), options);
        ASSERT_OK(runner->Begin());
        ASSERT_NE(saved_ctx, nullptr);

        rvenue->reject_category = ErrorCategory::kTimeout;
        types::OrderRequest buy;
        buy.symbol = kSymbol;
        buy.side = types::Side::kBuy;
        buy.type = types::OrderType::kLimit;
        buy.quantity = D("1");
        buy.limit_price = D("100");
        EXPECT_FALSE(saved_ctx->Venue().PlaceOrder(buy));
        rvenue->reject_category.reset();

        types::OrderRequest sell_short;
        sell_short.symbol = kSymbol;
        sell_short.side = types::Side::kSell;
        sell_short.type = types::OrderType::kLimit;
        sell_short.quantity = D("1");
        sell_short.limit_price = D("100");
        const int before = rvenue->attempts;
        auto blocked = saved_ctx->Venue().PlaceOrder(sell_short);
        ASSERT_FALSE(blocked);
        EXPECT_EQ(rvenue->attempts, before);  // blocked at OrderTracker!
        runner->End();
    }

    // 2. Non-short spot venue (no options.risk) where GetPositions() returns
    // {} and GetBalances() fails: CheckEntryHold surfaces "could not read
    // holdings" instead of swallowing the balance error!
    {
        saved_ctx = nullptr;
        auto fdata = std::make_shared<FakeDataSource>();
        auto rvenue = std::make_shared<RecordingVenue>();
        options = strategy::RunnerOptions{};
        runner = std::make_unique<strategy::Runner>(
            fdata, rvenue, std::make_unique<CtxCapture>(saved_ctx), options);
        ASSERT_OK(runner->Begin());
        ASSERT_NE(saved_ctx, nullptr);

        rvenue->reject_category = ErrorCategory::kTimeout;
        types::OrderRequest buy;
        buy.symbol = kSymbol;
        buy.side = types::Side::kBuy;
        buy.type = types::OrderType::kLimit;
        buy.quantity = D("1");
        buy.limit_price = D("100");
        EXPECT_FALSE(saved_ctx->Venue().PlaceOrder(buy));
        rvenue->reject_category.reset();

        rvenue->fail_balances = true;
        types::OrderRequest sell_spot;
        sell_spot.symbol = kSymbol;
        sell_spot.side = types::Side::kSell;
        sell_spot.type = types::OrderType::kMarket;
        sell_spot.quantity = D("0.5");
        auto err = saved_ctx->Venue().PlaceOrder(sell_spot);
        ASSERT_FALSE(err);
        EXPECT_NE(err.error().message.find("could not read holdings"),
                  std::string::npos);
        runner->End();
    }
}

TEST_F(RunnerTest,
       PartiallyClaimedOcoResolvesSecondLegOnPollWithoutDuplicatingFirstLeg) {
    using kestrel::testing::D;

    auto fdata = std::make_shared<FakeDataSource>();
    auto rvenue = std::make_shared<RecordingVenue>();
    rvenue->oco = true;
    rvenue->pushes = true;
    rvenue->positions = {{"AAPL", D("10"), D("100"), D("0")}};
    rvenue->balances = {{"USD", D("10000"), D("10000"), D("0")}};

    trading::RiskLimits limits;
    limits.max_daily_loss = D("1000");
    auto gated = std::make_shared<trading::RiskGatedVenue>(rvenue, limits);
    gated->NoteReferencePrice("AAPL", D("100"));
    ASSERT_OK(gated->ResetDailyBaseline());

    class OcoProbe : public strategy::Strategy {
       public:
        std::string_view Name() const override { return "oco_probe"; }
        Requirements Needs() const override {
            return {{"AAPL"}, {Timeframe::kM1}, false};
        }
        void OnStart(strategy::Context& c) override { ctx = &c; }
        void OnOrderUpdate(strategy::Context&,
                           const types::OrderStatus& st) override {
            updates.push_back(st);
        }
        strategy::Context* ctx = nullptr;
        std::vector<types::OrderStatus> updates;
    };

    auto probe_owner = std::make_unique<OcoProbe>();
    auto* probe = probe_owner.get();
    options = strategy::RunnerOptions{};
    options.unanswered_order_polls = 3;
    runner = std::make_unique<strategy::Runner>(
        fdata, gated, std::move(probe_owner), options);
    ASSERT_OK(runner->Begin());
    ASSERT_NE(probe->ctx, nullptr);

    // 1. Closing 2-leg OCO times out -> recorded in mUnanswered and held on
    // both OrderTracker and RiskGatedVenue.
    rvenue->oco_error = ErrorCategory::kTimeout;
    types::OcoRequest oco;
    oco.symbol = "AAPL";
    oco.side = types::Side::kSell;
    oco.quantity = D("10");
    oco.limit_price = D("120");
    oco.stop_price = D("90");
    EXPECT_FALSE(probe->ctx->Venue().PlaceOco(oco));
    rvenue->oco_error.reset();
    EXPECT_TRUE(gated->IsEntryHeld("AAPL"));

    // 2. Leg 0 (limit) arrives via pushed ExecutionUpdate BEFORE leg 1 (stop):
    // delivered once, while AAPL stays entry-held waiting for leg 1!
    types::OrderStatus leg0;
    leg0.order_id = "oco-lim-1";
    leg0.symbol = "AAPL";
    leg0.side = types::Side::kSell;
    leg0.type = types::OrderType::kLimit;
    leg0.time_in_force = types::TimeInForce::kGtc;
    leg0.quantity = D("10");
    leg0.limit_price = D("120");
    leg0.state = types::OrderState::kNew;
    rvenue->order_states["oco-lim-1"] = leg0;
    rvenue->pushed(trading::ExecutionUpdate{.order = leg0});
    EXPECT_TRUE(runner->Drain());

    ASSERT_EQ(probe->updates.size(), 1u);
    EXPECT_EQ(probe->updates[0].order_id, "oco-lim-1");
    EXPECT_TRUE(gated->IsEntryHeld("AAPL"));

    // 3. Next poll: venue now reports both oco-lim-1 and oco-stp-1 open.
    // LookupUnansweredForPoll must NOT short-circuit on 1-of-2 claimed legs;
    // ResolveUnanswered resolves ONLY leg 1 (no duplicate leg 0 update) and
    // releases the entry hold!
    types::OrderStatus leg1;
    leg1.order_id = "oco-stp-1";
    leg1.symbol = "AAPL";
    leg1.side = types::Side::kSell;
    leg1.type = types::OrderType::kStop;
    leg1.time_in_force = types::TimeInForce::kGtc;
    leg1.quantity = D("10");
    leg1.stop_price = D("90");
    leg1.state = types::OrderState::kNew;
    rvenue->order_states["oco-stp-1"] = leg1;
    rvenue->open_orders = {leg0, leg1};

    EXPECT_TRUE(runner->Drain());
    ASSERT_EQ(probe->updates.size(), 2u);
    EXPECT_EQ(probe->updates[1].order_id, "oco-stp-1");
    EXPECT_FALSE(gated->IsEntryHeld("AAPL"));

    runner->End();
}

TEST(SymbolInfoDustTest, ClassifiesAndFormatsLotMinOrderAndMinNotionalDust) {
    using kestrel::testing::D;
    const types::Symbol sym = "BTC/USDT";
    const types::SymbolInfo info{sym, D("0.01"), D("0.00001"), D("0.0001"),
                                 D("10")};

    EXPECT_FALSE(info.IsDust(D("0"), D("90000")));
    EXPECT_FALSE(info.IsDust(D("-0.000001"), D("90000")));

    const auto lot_dust = info.CheckDust(D("0.00000995"), D("90000"));
    ASSERT_TRUE(lot_dust.has_value());
    EXPECT_EQ(lot_dust->reason, types::SymbolInfo::DustReason::kLotSize);
    EXPECT_EQ(types::FormatDust(sym, D("0.00000995"), *lot_dust),
              "0.00000995 BTC on BTC/USDT, below the 0.00001 lot");

    const auto min_order_dust = info.CheckDust(D("0.00005"), D("90000"));
    ASSERT_TRUE(min_order_dust.has_value());
    EXPECT_EQ(min_order_dust->reason,
              types::SymbolInfo::DustReason::kMinOrderSize);
    EXPECT_EQ(types::FormatDust(sym, D("0.00005"), *min_order_dust),
              "0.00005 BTC on BTC/USDT, below the 0.0001 minimum order size");

    const auto notional_dust = info.CheckDust(D("0.0001"), D("90000"));
    ASSERT_TRUE(notional_dust.has_value());
    EXPECT_EQ(notional_dust->reason,
              types::SymbolInfo::DustReason::kMinNotional);
    EXPECT_EQ(
        types::FormatDust(sym, D("0.0001"), *notional_dust),
        "0.0001 BTC on BTC/USDT, below the 10 USDT minimum notional "
        "(9 at 90000)");

    // Exact thresholds and missing/non-positive price are not dust.
    EXPECT_FALSE(info.IsDust(D("0.0002"), D("50000")));
    EXPECT_FALSE(info.IsDust(D("0.0001"), std::nullopt));
    EXPECT_FALSE(info.IsDust(D("0.0001"), D("0")));
}

TEST_F(RunnerTest, WarnsWhenNonDustHoldingHasNoClosingOrderOnStop) {
    using kestrel::testing::D;
    // 1. Venue-reported position with no closing order left open.
    {
        LogCapture captured;
        options.cancel_entries_on_stop = true;
        Build();
        ASSERT_OK(runner->Begin());
        venue->open_orders = {
            OpenOrder("entry", Side::kBuy, OrderType::kStop, "1")};
        venue->positions = {PositionOf("1")};
        runner->End();
        EXPECT_EQ(venue->cancels, (Ids{"entry"}));
        EXPECT_TRUE(captured.SawAt(
            spdlog::level::warn,
            "BTC/USD is held with no order left open to close it"));
        EXPECT_FALSE(captured.Saw("dust:"));
    }

    // 2. Spot balance with no closing order left open.
    {
        LogCapture captured;
        auto spot_venue = std::make_shared<kestrel::testing::RecordingVenue>();
        auto strat = std::make_unique<RecordingStrategy>();
        strat->requirements.symbols = {kSymbol};
        strat->requirements.bar_timeframes = {Timeframe::kH1};
        strat->requirements.warmup_bars = 3;
        strategy::RunnerOptions opts;
        opts.cancel_entries_on_stop = true;
        strategy::Runner r(data, spot_venue, std::move(strat), opts,
                           [] { return Hour(5); });
        ASSERT_OK(r.Begin());
        spot_venue->balances = {types::Balance{"BTC", D("1"), D("1"), {}}};
        r.End();
        EXPECT_TRUE(captured.SawAt(
            spdlog::level::warn,
            "BTC/USD is held with no order left open to close it"));
        EXPECT_FALSE(captured.Saw("dust:"));
    }
}

TEST_F(RunnerTest, DustSuppressesUnprotectedWarningAndLogsSummaryOnStop) {
    using kestrel::testing::D;
    class DustDataSource : public FakeDataSource {
       public:
        types::SymbolInfo info{"BTC/USDT", D("0.01"), D("0.00001"),
                               D("0.0001"), D("10")};
        types::Result<types::SymbolInfo> GetSymbolInfo(
            const types::Symbol&) override {
            return info;
        }
    };

    const auto run_case = [&](const char* qty, types::SymbolInfo rules,
                              const char* bar_close,
                              const std::string& expected_summary) {
        LogCapture captured;
        auto custom_data = std::make_shared<DustDataSource>();
        custom_data->info = std::move(rules);
        types::Bar bar = BarAt(3);
        bar.close = D(bar_close);
        custom_data->history = {bar};

        auto custom_venue =
            std::make_shared<kestrel::testing::RecordingVenue>();
        custom_venue->balances = {
            types::Balance{"BTC", D(qty), D(qty), {}},
        };
        auto strat = std::make_unique<RecordingStrategy>();
        strat->requirements.symbols = {"BTC/USDT"};
        strat->requirements.bar_timeframes = {Timeframe::kH1};
        strat->requirements.warmup_bars = 1;

        strategy::RunnerOptions opts;
        opts.cancel_entries_on_stop = true;
        strategy::Runner r(custom_data, custom_venue, std::move(strat), opts,
                           [] { return Hour(4); });
        ASSERT_OK(r.Begin());
        r.End();

        EXPECT_FALSE(captured.Saw("held with no order left open to close it"))
            << expected_summary;
        EXPECT_TRUE(captured.SawAt(spdlog::level::info, expected_summary))
            << expected_summary;
    };

    run_case("0.00000995",
             {"BTC/USDT", D("0.01"), D("0.00001"), D("0.0001"), D("10")},
             "90000",
             "dust: 0.00000995 BTC on BTC/USDT, below the 0.00001 lot");
    run_case("0.00005",
             {"BTC/USDT", D("0.01"), D("0.00001"), D("0.0001"), D("10")},
             "90000",
             "dust: 0.00005 BTC on BTC/USDT, below the 0.0001 minimum order "
             "size");
    run_case("0.00005",
             {"BTC/USDT", D("0.01"), D("0.00001"), D("0.00001"), D("10")},
             "90000",
             "dust: 0.00005 BTC on BTC/USDT, below the 10 USDT minimum "
             "notional (4.5 at 90000)");
}

TEST_F(RunnerTest, AdoptForGateIgnoresDustHoldings) {
    using kestrel::testing::D;
    LogCapture captured;
    trading::RiskLimits limits;
    limits.max_loss_per_position = D("0.01");
    options.risk = limits;
    venue->balances = {types::Balance{"BTC", D("0.0005"), D("0.0005"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("0.0005")}};

    // FakeDataSource has lot_size = 0.001, min_order_size = 0.001, so 0.0005
    // is dust: neither logged as taken over nor closed by the gate.
    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_FALSE(captured.Saw("the strategy took over at its start"));
    runner->RiskGate()->NoteReferencePrice(kSymbol, D("0.01"));
    EXPECT_TRUE(venue->orders.empty());
    runner->End();
}

TEST_F(RunnerTest,
       SharedBaseStopDustCheckFailsClosedWhenSiblingSymbolInfoFails) {
    using kestrel::testing::D;
    class FlakySiblingDataSource : public FakeDataSource {
       public:
        bool fail_sibling = false;
        types::Result<types::SymbolInfo> GetSymbolInfo(
            const types::Symbol& sym) override {
            if (fail_sibling && sym == "BTC/USD") {
                return types::MakeError(ErrorCategory::kNetwork, "down");
            }
            return types::SymbolInfo{sym, D("0.01"), D("0.0001"), D("0.0001"),
                                     {}};
        }
    };

    LogCapture captured;
    auto custom_data = std::make_shared<FlakySiblingDataSource>();
    custom_data->history = {BarAt(3)};
    auto custom_venue = std::make_shared<kestrel::testing::RecordingVenue>();
    custom_venue->balances = {
        types::Balance{"BTC", D("0.00005"), D("0.00005"), {}},
    };
    auto strat = std::make_unique<RecordingStrategy>();
    strat->requirements.symbols = {"BTC/USDT", "BTC/USD"};
    strat->requirements.bar_timeframes = {Timeframe::kH1};
    strat->requirements.warmup_bars = 1;

    strategy::RunnerOptions opts;
    opts.cancel_entries_on_stop = true;
    strategy::Runner r(custom_data, custom_venue, std::move(strat), opts,
                       [] { return Hour(4); });
    ASSERT_OK(r.Begin());
    custom_data->fail_sibling = true;
    r.End();

    EXPECT_TRUE(captured.SawAt(
        spdlog::level::warn,
        "BTC/USDT is held with no order left open to close it"));
    EXPECT_FALSE(captured.Saw("dust:"));
}

TEST_F(RunnerTest,
       AdoptForGateDoesNotCountDustHistoryWhenUnpricedExcessRemains) {
    using kestrel::testing::D;
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    LogCapture captured;
    data->history.clear();
    strategy->requirements.warmup_bars = 0;
    options.risk = trading::RiskLimits{};
    options.starting_fills = [](trading::TradingVenue&, const Clock& clock) {
        types::Fill tiny;
        tiny.fill_id = "tiny-1";
        tiny.symbol = kSymbol;
        tiny.side = Side::kBuy;
        tiny.quantity = D("0.0005");  // below FakeDataSource 0.001 lot_size
        tiny.price = D("100");
        tiny.time = Hour(1);
        return types::Result<StartingFills>(StartingFills{clock(), {tiny}});
    };
    venue->balances = {types::Balance{"BTC", D("2"), D("2"), {}}};
    strategy->adopted =
        std::map<types::Symbol, types::Decimal>{{kSymbol, D("2")}};

    Build();
    ASSERT_OK(runner->Begin());
    EXPECT_TRUE(captured.SawAt(spdlog::level::warn,
                               "the gate does not count them, close them"));
    EXPECT_FALSE(captured.Saw("counting 0.0005"));
    ASSERT_OK(runner->RiskGate()->Halt("test"));
    types::OrderRequest sell_dust;
    sell_dust.symbol = kSymbol;
    sell_dust.side = Side::kSell;
    sell_dust.type = OrderType::kMarket;
    sell_dust.quantity = D("0.0005");
    EXPECT_FALSE(runner->RiskGate()->PlaceOrder(sell_dust));
    runner->End();
}

TEST_F(RunnerTest, BareTickerOwnDustTreatedAsFlatDoesNotTriggerHoldingsDrift) {
    using kestrel::testing::D;
    class BareTickerDataSource : public FakeDataSource {
       public:
        types::Result<types::SymbolInfo> GetSymbolInfo(
            const types::Symbol& sym) override {
            // lot_size = 0.01, min_order_size = 1 -> 0.2 shares is > lot_size
            // tolerance (0.01, 0 fee slack on bare ticker) yet is dust (< 1).
            return types::SymbolInfo{sym, D("0.01"), D("0.01"), D("1"), {}};
        }
    };

    LogCapture captured;
    std::atomic<std::int64_t> sim_ms{
        std::chrono::duration_cast<std::chrono::milliseconds>(
            Hour(5).time_since_epoch())
            .count()};
    auto custom_data = std::make_shared<BareTickerDataSource>();
    custom_data->history = {BarAt(4)};
    auto custom_venue = std::make_shared<kestrel::testing::RecordingVenue>();
    custom_venue->pushes = true;
    auto strat_owner = std::make_unique<RecordingStrategy>();
    auto* strat = strat_owner.get();
    strat->requirements.symbols = {"AAPL"};
    strat->requirements.bar_timeframes = {Timeframe::kH1};
    strat->requirements.warmup_bars = 1;
    strat->held = std::map<types::Symbol, types::Decimal>{{"AAPL", D("0")}};

    strategy::RunnerOptions opts;
    opts.fill_poll_interval = std::chrono::milliseconds::zero();
    opts.fill_backstop_interval = std::chrono::milliseconds::zero();
    opts.stale_quote_warning = std::chrono::milliseconds::zero();
    opts.late_bar_error = std::chrono::milliseconds::zero();
    opts.holdings_check_interval = std::chrono::seconds(10);
    opts.max_idle_sleep = std::chrono::milliseconds(1);

    std::unique_ptr<strategy::Runner> r;
    int step = 0;
    opts.on_loop_turn = [&] {
        ++step;
        if (step == 1) {
            const auto now_ts = types::FromEpochMillis(sim_ms.load());
            types::Fill buy;
            buy.fill_id = "aapl-dust-1";
            buy.order_id = "ord-1";
            buy.symbol = "AAPL";
            buy.side = Side::kBuy;
            buy.quantity = D("0.2");
            buy.price = D("150");
            buy.time = now_ts;
            custom_venue->fills = {buy};
            custom_venue->balances = {
                types::Balance{"AAPL", D("0.2"), D("0.2"), {}}};
            custom_venue->Push(trading::ExecutionUpdate{.fill = buy});
        } else if (step <= 3) {
            sim_ms.fetch_add(15'000);
        } else {
            r->Stop();
        }
    };

    r = std::make_unique<strategy::Runner>(
        custom_data, custom_venue, std::move(strat_owner), opts,
        [&sim_ms] { return types::FromEpochMillis(sim_ms.load()); });
    ASSERT_OK(r->Run());
    EXPECT_EQ(strat->fills, (Ids{"aapl-dust-1"}));
    EXPECT_FALSE(captured.Saw("holdings mismatch"));
}

// ============================================================================
// Multi-Slot Runner, OrderTracker Reserved-Cash Overlay, ScopedVenue,
// Per-Symbol run_id, and Fault Isolation Tests
// ============================================================================

class MultiSlotDataSource : public FakeDataSource {
   public:
    struct BarSubRecord {
        std::vector<std::string> symbols;
        Timeframe timeframe;
        data::BarCallback cb;
    };

    std::vector<BarSubRecord> bar_subs;
    std::vector<std::vector<std::string>> quote_subs;

    types::Result<std::unique_ptr<data::Subscription>> StreamBars(
        const std::vector<std::string>& syms, Timeframe tf,
        data::BarCallback cb) override {
        if (fail_stream_bars) {
            return types::MakeError(ErrorCategory::kNotImplemented, "no");
        }
        bar_callback = cb;
        bar_subs.push_back(BarSubRecord{syms, tf, std::move(cb)});
        return std::unique_ptr<data::Subscription>(new Sub(stops));
    }

    types::Result<std::unique_ptr<data::Subscription>> StreamQuotes(
        const std::vector<std::string>& syms, data::QuoteCallback cb) override {
        if (fail_stream_quotes) {
            return types::MakeError(ErrorCategory::kNetwork, "no quotes");
        }
        quote_subs.push_back(syms);
        quote_callback = std::move(cb);
        if (quote_on_subscribe) {
            quote_callback(*quote_on_subscribe);
        }
        return std::unique_ptr<data::Subscription>(new Sub(stops));
    }

    types::Result<types::SymbolInfo> GetSymbolInfo(
        const types::Symbol& sym) override {
        if (unknown_symbol) {
            return types::MakeError(ErrorCategory::kNotFound, "none");
        }
        return types::SymbolInfo{sym,
                                 types::Decimal(1, 2),
                                 types::Decimal(1, 3),
                                 types::Decimal(1, 3),
                                 {}};
    }

    void EmitBar(const types::Symbol& sym, Timeframe tf,
                 const types::Bar& bar) {
        for (const auto& sub : bar_subs) {
            if (sub.timeframe == tf &&
                std::ranges::find(sub.symbols, sym) != sub.symbols.end()) {
                sub.cb(sym, tf, bar);
            }
        }
    }
};

class InMemoryStateStore : public strategy::StateStore {
   public:
    std::map<std::string, std::string> kv;

    types::Result<std::optional<std::string>> Load(
        const std::string& key) override {
        const auto it = kv.find(key);
        if (it == kv.end()) {
            return std::optional<std::string>{std::nullopt};
        }
        return std::optional<std::string>{it->second};
    }

    types::Result<void> Save(const std::string& key,
                             const std::string& value) override {
        kv[key] = value;
        return {};
    }

    types::Result<void> Erase(const std::string& key) override {
        kv.erase(key);
        return {};
    }
};

class ProbeSlotStrategy : public strategy::Strategy {
   public:
    explicit ProbeSlotStrategy(std::string strat_name, Requirements req)
        : mName(std::move(strat_name)), requirements(std::move(req)) {}

    std::string_view Name() const override { return mName; }
    Requirements Needs() const override { return requirements; }
    bool MayAdopt() const override { return !adopted_positions.empty(); }
    std::map<types::Symbol, types::Decimal> AdoptedPositions() const override {
        return adopted_positions;
    }
    std::optional<std::map<types::Symbol, types::Decimal>> HeldPositions()
        const override {
        return held_positions;
    }

    void OnStart(strategy::Context& ctx) override {
        saved_ctx = &ctx;
        log_prefix_on_start = std::string(ctx.Log().Prefix());
        if (on_start) {
            on_start(ctx);
        }
        started = true;
    }

    void OnBar(strategy::Context& ctx, const types::Symbol& sym, Timeframe tf,
               const types::Bar& bar) override {
        bars_seen.emplace_back(sym, tf, bar.open_time);
        last_window_size = ctx.Bars(sym, tf).size();
        if (on_bar) {
            on_bar(ctx, sym, tf, bar);
        }
    }

    void OnQuote(strategy::Context& ctx, const types::Quote& q) override {
        quotes_seen.push_back(q.symbol);
        if (on_quote) {
            on_quote(ctx, q);
        }
    }

    void OnFill(strategy::Context& ctx, const types::Fill& f) override {
        fills_seen.push_back(f.fill_id);
        if (on_fill) {
            on_fill(ctx, f);
        }
    }

    void OnOrderUpdate(strategy::Context& ctx,
                       const types::OrderStatus& st) override {
        updates_seen.emplace_back(st.order_id, st.state);
        if (on_update) {
            on_update(ctx, st);
        }
    }

    void OnTimer(strategy::Context& ctx) override {
        ++timers_seen;
        if (on_timer) {
            on_timer(ctx);
        }
    }

    void OnSessionOpen(strategy::Context& ctx) override {
        ++session_opens;
        if (on_session_open) {
            on_session_open(ctx);
        }
    }

    void OnSessionClosing(strategy::Context& ctx,
                          types::Timestamp close) override {
        ++session_closings;
        if (on_session_closing) {
            on_session_closing(ctx, close);
        }
    }

    void OnStop(strategy::Context& ctx) override {
        stopped = true;
        if (on_stop) {
            on_stop(ctx);
        }
    }

    std::string mName;
    Requirements requirements;
    std::map<types::Symbol, types::Decimal> adopted_positions;
    std::optional<std::map<types::Symbol, types::Decimal>> held_positions;

    strategy::Context* saved_ctx = nullptr;
    std::string log_prefix_on_start;
    bool started = false;
    bool stopped = false;
    int timers_seen = 0;
    int session_opens = 0;
    int session_closings = 0;
    std::size_t last_window_size = 0;
    std::vector<std::tuple<types::Symbol, Timeframe, types::Timestamp>>
        bars_seen;
    std::vector<types::Symbol> quotes_seen;
    std::vector<std::string> fills_seen;
    std::vector<std::pair<std::string, types::OrderState>> updates_seen;

    std::function<void(strategy::Context&)> on_start;
    std::function<void(strategy::Context&, const types::Symbol&, Timeframe,
                       const types::Bar&)>
        on_bar;
    std::function<void(strategy::Context&, const types::Quote&)> on_quote;
    std::function<void(strategy::Context&, const types::Fill&)> on_fill;
    std::function<void(strategy::Context&, const types::OrderStatus&)>
        on_update;
    std::function<void(strategy::Context&)> on_timer;
    std::function<void(strategy::Context&)> on_session_open;
    std::function<void(strategy::Context&, types::Timestamp)>
        on_session_closing;
    std::function<void(strategy::Context&)> on_stop;
};

TEST(RunnerTestMultiSlot, PerSymbolRunIdOnPaperBinanceUSAndKraken) {
    using kestrel::testing::D;
    using kestrel::testing::QueryValue;
    using kestrel::testing::RoutedHttp;

    // 1. PaperTradingVenue::SetSymbolRunId & DefaultQuoteAsset().
    {
        auto ds = std::make_shared<MultiSlotDataSource>();
        trading::PaperOptions popts;
        popts.default_quote_asset = "USDT";
        popts.initial_balances = {{"USD", D("100000")}, {"USDT", D("100000")}};
        trading::PaperTradingVenue paper(ds, popts);
        EXPECT_EQ(paper.DefaultQuoteAsset(), "USDT");

        paper.SetRunId(10);
        paper.SetSymbolRunId("btc-usd", 101);
        paper.SetSymbolRunId("ETH/USD", 202);

        for (const char* sym : {"BTC/USD", "ETH/USD", "SOL/USD"}) {
            types::Quote q;
            q.symbol = sym;
            q.bid = D("100");
            q.ask = D("101");
            paper.OnQuote(q);
        }

        types::OrderRequest req;
        req.side = Side::kBuy;
        req.type = OrderType::kLimit;
        req.quantity = D("1");
        req.limit_price = D("90");

        req.symbol = "BTC/USD";
        auto ack_btc = paper.PlaceOrder(req);
        ASSERT_OK(ack_btc);
        EXPECT_TRUE(ack_btc->order_id.starts_with("PAPER-101-O"))
            << ack_btc->order_id;

        req.symbol = "ETH/USD";
        auto ack_eth = paper.PlaceOrder(req);
        ASSERT_OK(ack_eth);
        EXPECT_TRUE(ack_eth->order_id.starts_with("PAPER-202-O"))
            << ack_eth->order_id;

        req.symbol = "SOL/USD";
        auto ack_sol = paper.PlaceOrder(req);
        ASSERT_OK(ack_sol);
        EXPECT_TRUE(ack_sol->order_id.starts_with("PAPER-10-O"))
            << ack_sol->order_id;

        types::OcoRequest oco;
        oco.symbol = "BTC/USD";
        oco.side = Side::kBuy;
        oco.quantity = D("1");
        oco.limit_price = D("95");
        oco.stop_price = D("105");
        auto oco_ack = paper.PlaceOco(oco);
        ASSERT_OK(oco_ack);
        EXPECT_TRUE(oco_ack->limit.order_id.starts_with("PAPER-101-O"))
            << oco_ack->limit.order_id;
        auto open_st = paper.GetOrder(oco_ack->limit.order_id);
        ASSERT_OK(open_st);
        EXPECT_TRUE(open_st->oco_id.starts_with("PAPER-101-OCO"))
            << open_st->oco_id;
    }

    // 2. BinanceUSTradingVenue::SetSymbolRunId & OwnsClientOrderId.
    {
        class RulesDs : public FakeDataSource {
           public:
            types::Result<types::SymbolInfo> GetSymbolInfo(
                const types::Symbol& sym) override {
                return types::SymbolInfo{sym, D("0.01"), D("0.001"), D("0.001"),
                                         D("1")};
            }
        };
        constexpr std::int64_t kNowMs = 1'700'000'000'000;
        auto http = std::make_shared<RoutedHttp>();
        http->Push("/api/v3/time",
                   "{\"serverTime\":" + std::to_string(kNowMs) + "}");
        trading::BinanceUSApi::Options bopts;
        bopts.clock = [] { return types::FromEpochMillis(kNowMs); };
        bopts.weight_per_second = 100'000;
        bopts.weight_burst = 100'000;
        bopts.orders_per_second = 100'000;
        bopts.order_burst = 100'000;

        trading::BinanceUSTradingVenue binance(
            config::BinanceUSCredentials{"key", "secret"},
            std::make_shared<RulesDs>(), {"BTC/USDT", "ETH/USDT", "SOL/USDT"},
            http, bopts);
        binance.SetRunId(10);
        binance.SetSymbolRunId("btc-usdt", 101);
        binance.SetSymbolRunId("ETH/USDT", 202);

        auto push_order_reply = [&](const std::string& native_sym, int id) {
            http->PushBodyFn(
                "/api/v3/order", [=](const net::HttpRequest& r) -> std::string {
                    const std::string cid =
                        QueryValue(r.raw_query, "newClientOrderId");
                    return "{\"symbol\":\"" + native_sym +
                           "\",\"orderId\":" + std::to_string(id) +
                           ",\"clientOrderId\":\"" + cid +
                           "\",\"price\":\"90.00\",\"origQty\":\"1.000\","
                           "\"executedQty\":\"0.000\","
                           "\"cummulativeQuoteQty\":\"0.00\","
                           "\"status\":\"NEW\",\"timeInForce\":\"GTC\","
                           "\"type\":\"LIMIT\",\"side\":\"BUY\","
                           "\"stopPrice\":\"0.00\",\"transactTime\":1700000000"
                           "000}";
                });
        };

        push_order_reply("BTCUSDT", 1);
        types::OrderRequest req;
        req.symbol = "BTC/USDT";
        req.side = Side::kBuy;
        req.type = OrderType::kLimit;
        req.quantity = D("1");
        req.limit_price = D("90");
        auto ack1 = binance.PlaceOrder(req);
        ASSERT_OK(ack1);
        EXPECT_TRUE(ack1->client_order_id.starts_with("kst-101-"))
            << ack1->client_order_id;

        http->Push("/api/v3/order/test", "{}");
        req.symbol = "ETH/USDT";
        ASSERT_OK(binance.TestOrder(req));
        const auto test_reqs = http->To("/api/v3/order/test");
        ASSERT_EQ(test_reqs.size(), 1u);
        const std::string eth_cid =
            QueryValue(test_reqs[0].raw_query, "newClientOrderId");
        EXPECT_TRUE(eth_cid.starts_with("kst-202-")) << eth_cid;

        push_order_reply("SOLUSDT", 2);
        req.symbol = "SOL/USDT";
        auto ack3 = binance.PlaceOrder(req);
        ASSERT_OK(ack3);
        EXPECT_TRUE(ack3->client_order_id.starts_with("kst-10-"))
            << ack3->client_order_id;

        http->PushBodyFn(
            "/api/v3/order/oco", [](const net::HttpRequest& r) -> std::string {
                const std::string lim_cid =
                    QueryValue(r.raw_query, "limitClientOrderId");
                const std::string stp_cid =
                    QueryValue(r.raw_query, "stopClientOrderId");
                const std::string lst_cid =
                    QueryValue(r.raw_query, "listClientOrderId");
                EXPECT_TRUE(lst_cid.starts_with("kst-101-")) << lst_cid;
                return "{\"orderListId\":55,\"listClientOrderId\":\"" +
                       lst_cid +
                       "\",\"symbol\":\"BTCUSDT\",\"orders\":["
                       "{\"symbol\":\"BTCUSDT\",\"orderId\":11,"
                       "\"clientOrderId\":\"" +
                       lim_cid +
                       "\"},{\"symbol\":\"BTCUSDT\",\"orderId\":12,"
                       "\"clientOrderId\":\"" +
                       stp_cid +
                       "\"}],\"orderReports\":["
                       "{\"symbol\":\"BTCUSDT\",\"orderId\":11,"
                       "\"orderListId\":55,\"clientOrderId\":\"" +
                       lim_cid +
                       "\",\"transactTime\":1700000000000,\"price\":\"90.00\","
                       "\"origQty\":\"1.000\",\"executedQty\":\"0.000\","
                       "\"cummulativeQuoteQty\":\"0.00\",\"status\":\"NEW\","
                       "\"timeInForce\":\"GTC\",\"type\":\"LIMIT_MAKER\","
                       "\"side\":\"BUY\"},"
                       "{\"symbol\":\"BTCUSDT\",\"orderId\":12,"
                       "\"orderListId\":55,\"clientOrderId\":\"" +
                       stp_cid +
                       "\",\"transactTime\":1700000000000,\"price\":\"0.00\","
                       "\"origQty\":\"1.000\",\"executedQty\":\"0.000\","
                       "\"cummulativeQuoteQty\":\"0.00\",\"status\":\"NEW\","
                       "\"timeInForce\":\"GTC\",\"type\":\"STOP_LOSS\","
                       "\"side\":\"BUY\",\"stopPrice\":\"110.00\"}]}";
            });
        types::OcoRequest oco;
        oco.symbol = "BTC/USDT";
        oco.side = Side::kBuy;
        oco.quantity = D("1");
        oco.limit_price = D("90");
        oco.stop_price = D("110");
        auto oco_ack = binance.PlaceOco(oco);
        ASSERT_OK(oco_ack);
        EXPECT_TRUE(oco_ack->limit.client_order_id.starts_with("kst-101-"));
        EXPECT_TRUE(oco_ack->stop.client_order_id.starts_with("kst-101-"));

        EXPECT_TRUE(binance.OwnsClientOrderId(ack1->client_order_id));
        EXPECT_TRUE(binance.OwnsClientOrderId(eth_cid));
        EXPECT_TRUE(binance.OwnsClientOrderId(ack3->client_order_id));
        EXPECT_FALSE(binance.OwnsClientOrderId("kst-999-zzzz-1"));
    }

    // 3. KrakenTradingVenue::SetSymbolRunId & OwnsClientOrderId.
    {
        constexpr const char* kKrakenSecret =
            "kQH5HW/8p1uGOVjbgWA7FunAmGO8lsSUXNsu3eow76sz84Q18fWxnyRzBHCd3pd5nE"
            "9qa99HAZtuZuj6F1huXg==";
        auto http = std::make_shared<RoutedHttp>();
        auto ds = std::make_shared<MultiSlotDataSource>();
        trading::KrakenTradingVenue::Options kopts;
        kopts.rest_base_url = "https://api.kraken.test";
        kopts.counter_per_second = 10'000;
        kopts.counter_burst = 10'000;
        kopts.orders_per_second = 10'000;
        kopts.order_burst = 10'000;
        kopts.clock = [] {
            return types::FromEpochMillis(1'700'000'000'123);
        };

        trading::KrakenTradingVenue kraken(
            config::KrakenCredentials{"kraken-key", kKrakenSecret}, ds,
            {"BTC/USD", "ETH/USD", "SOL/USD"}, http, kopts);
        kraken.SetRunId(10);
        kraken.SetSymbolRunId("btc-usd", 101);
        kraken.SetSymbolRunId("ETH/USD", 202);

        auto form_val = [](std::string_view body, std::string_view key) {
            while (!body.empty()) {
                const auto amp = body.find('&');
                const auto part = body.substr(0, amp);
                const auto eq = part.find('=');
                if (eq != std::string_view::npos &&
                    util::UrlDecode(part.substr(0, eq)) == key) {
                    return util::UrlDecode(part.substr(eq + 1));
                }
                if (amp == std::string_view::npos) {
                    break;
                }
                body.remove_prefix(amp + 1);
            }
            return std::string{};
        };

        http->Push("/0/private/AddOrder",
                   "{\"error\":[],\"result\":{\"txid\":[\"O-BTC-1\"]}}");
        types::OrderRequest req;
        req.symbol = "BTC/USD";
        req.side = Side::kBuy;
        req.type = OrderType::kLimit;
        req.quantity = D("1");
        req.limit_price = D("90");
        auto k_btc = kraken.PlaceOrder(req);
        ASSERT_OK(k_btc);
        EXPECT_TRUE(k_btc->client_order_id.starts_with("kst-101-"))
            << k_btc->client_order_id;
        EXPECT_LE(k_btc->client_order_id.size(), 18u);

        http->Push("/0/private/AddOrder",
                   "{\"error\":[],\"result\":{\"descr\":{\"order\":\"ok\"}}}");
        req.symbol = "ETH/USD";
        ASSERT_OK(kraken.TestOrder(req));
        ASSERT_EQ(http->requests.size(), 2u);
        const std::string k_eth_cid =
            form_val(http->requests[1].body, "cl_ord_id");
        EXPECT_TRUE(k_eth_cid.starts_with("kst-202-")) << k_eth_cid;

        http->Push("/0/private/AddOrder",
                   "{\"error\":[],\"result\":{\"txid\":[\"O-SOL-1\"]}}");
        req.symbol = "SOL/USD";
        auto k_sol = kraken.PlaceOrder(req);
        ASSERT_OK(k_sol);
        EXPECT_TRUE(k_sol->client_order_id.starts_with("kst-10-"))
            << k_sol->client_order_id;

        EXPECT_TRUE(kraken.OwnsClientOrderId(k_btc->client_order_id));
        EXPECT_TRUE(kraken.OwnsClientOrderId(k_eth_cid));
        EXPECT_TRUE(kraken.OwnsClientOrderId(k_sol->client_order_id));
        EXPECT_FALSE(kraken.OwnsClientOrderId("kst-999-zzzz-1"));
    }
}

TEST(RunnerTestMultiSlot, ValidatesSlotsAndDisjointSymbolsAndBaseAssets) {
    auto ds = std::make_shared<MultiSlotDataSource>();
    ds->history = {BarAt(3), BarAt(4)};
    auto rv = std::make_shared<RecordingVenue>();

    // 1. Empty slots vector.
    {
        strategy::Runner r(ds, rv, std::vector<strategy::RunnerSlot>{}, {},
                           [] { return Hour(5); });
        const auto res = r.Begin();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }

    // 2. Null strategy pointer in a slot.
    {
        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(strategy::RunnerSlot{"null_slot", nullptr, {}, {}});
        strategy::Runner r(ds, rv, std::move(slots), {},
                           [] { return Hour(5); });
        const auto res = r.Begin();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }

    // 3. Empty Needs().symbols.
    {
        Requirements req;
        req.bar_timeframes = {Timeframe::kH1};
        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(strategy::RunnerSlot{
            "no_sym", std::make_unique<ProbeSlotStrategy>("p", req), {}, {}});
        strategy::Runner r(ds, rv, std::move(slots), {},
                           [] { return Hour(5); });
        const auto res = r.Begin();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }

    // 4. Subscribes to neither quotes nor bars.
    {
        Requirements req;
        req.symbols = {"BTC/USD"};
        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(strategy::RunnerSlot{
            "no_feed", std::make_unique<ProbeSlotStrategy>("p", req), {}, {}});
        strategy::Runner r(ds, rv, std::move(slots), {},
                           [] { return Hour(5); });
        const auto res = r.Begin();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }

    // 5. Duplicate normalized symbol ("BTC/USD" vs "btc-usd").
    {
        Requirements req_a;
        req_a.symbols = {"BTC/USD"};
        req_a.bar_timeframes = {Timeframe::kH1};
        Requirements req_b;
        req_b.symbols = {"btc-usd"};
        req_b.bar_timeframes = {Timeframe::kH1};
        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(strategy::RunnerSlot{
            "a", std::make_unique<ProbeSlotStrategy>("a", req_a), {}, {}});
        slots.push_back(strategy::RunnerSlot{
            "b", std::make_unique<ProbeSlotStrategy>("b", req_b), {}, {}});
        strategy::Runner r(ds, rv, std::move(slots), {},
                           [] { return Hour(5); });
        const auto res = r.Begin();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }

    // 6. Shared pair base asset ("BTC/USD" vs "BTC/USDT").
    {
        Requirements req_a;
        req_a.symbols = {"BTC/USD"};
        req_a.bar_timeframes = {Timeframe::kH1};
        Requirements req_b;
        req_b.symbols = {"BTC/USDT"};
        req_b.bar_timeframes = {Timeframe::kH1};
        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(strategy::RunnerSlot{
            "btc_usd", std::make_unique<ProbeSlotStrategy>("a", req_a), {},
            {}});
        slots.push_back(strategy::RunnerSlot{
            "btc_usdt", std::make_unique<ProbeSlotStrategy>("b", req_b), {},
            {}});
        strategy::Runner r(ds, rv, std::move(slots), {},
                           [] { return Hour(5); });
        const auto res = r.Begin();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }

    // 6b. One slot's quote is another's base ("ETH/BTC" beside "BTC/USD").
    {
        Requirements req_a;
        req_a.symbols = {"ETH/BTC"};
        req_a.bar_timeframes = {Timeframe::kH1};
        Requirements req_b;
        req_b.symbols = {"BTC/USD"};
        req_b.bar_timeframes = {Timeframe::kH1};
        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(strategy::RunnerSlot{
            "eth_btc", std::make_unique<ProbeSlotStrategy>("a", req_a), {},
            {}});
        slots.push_back(strategy::RunnerSlot{
            "btc_usd", std::make_unique<ProbeSlotStrategy>("b", req_b), {},
            {}});
        strategy::Runner r(ds, rv, std::move(slots), {},
                           [] { return Hour(5); });
        const auto res = r.Begin();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
        EXPECT_NE(res.error().message.find("quotes in BTC"), std::string::npos)
            << res.error().message;
    }

    // 7. Empty or duplicate resolved slot labels in multi-slot mode.
    {
        Requirements req_a;
        req_a.symbols = {"BTC/USD"};
        req_a.bar_timeframes = {Timeframe::kH1};
        std::vector<strategy::RunnerSlot> empty_lbl;
        empty_lbl.push_back(strategy::RunnerSlot{
            "", std::make_unique<ProbeSlotStrategy>("", req_a), {}, {}});
        strategy::Runner r_empty(ds, rv, std::move(empty_lbl), {},
                                 [] { return Hour(5); });
        const auto res_empty = r_empty.Begin();
        ASSERT_FALSE(res_empty.has_value());
        EXPECT_EQ(res_empty.error().category, ErrorCategory::kInvalidArgument);

        Requirements req_b;
        req_b.symbols = {"ETH/USD"};
        req_b.bar_timeframes = {Timeframe::kH1};
        std::vector<strategy::RunnerSlot> dup_lbl;
        dup_lbl.push_back(strategy::RunnerSlot{
            "", std::make_unique<ProbeSlotStrategy>("mr", req_a), {}, {}});
        dup_lbl.push_back(strategy::RunnerSlot{
            "", std::make_unique<ProbeSlotStrategy>("mr", req_b), {}, {}});
        strategy::Runner r_dup(ds, rv, std::move(dup_lbl), {},
                               [] { return Hour(5); });
        const auto res_dup = r_dup.Begin();
        ASSERT_FALSE(res_dup.has_value());
        EXPECT_EQ(res_dup.error().category, ErrorCategory::kInvalidArgument);
    }
}

// A slot trades and sees only its own symbols: it cannot place on, cancel,
// or read a sibling's orders, fills or positions, and a faulted slot's venue
// refuses new orders while its siblings trade on.
TEST(RunnerTestMultiSlot, ScopedVenueKeepsEachSlotToItsOwnSymbols) {
    using kestrel::testing::D;
    auto ds = std::make_shared<MultiSlotDataSource>();
    types::Bar b300 = BarAt(4);
    b300.open = b300.high = b300.low = b300.close = D("300");
    ds->history = {b300};
    auto rv = std::make_shared<RecordingVenue>();
    rv->balances = {types::Balance{"USD", D("10000"), D("10000"), D("0")}};

    Requirements req_a;
    req_a.symbols = {"BTC/USD"};
    req_a.bar_timeframes = {Timeframe::kH1};
    req_a.warmup_bars = 1;
    Requirements req_b = req_a;
    req_b.symbols = {"ETH/USD"};
    auto sa_own = std::make_unique<ProbeSlotStrategy>("sa", req_a);
    auto sb_own = std::make_unique<ProbeSlotStrategy>("sb", req_b);
    auto* sa = sa_own.get();
    auto* sb = sb_own.get();
    std::vector<strategy::RunnerSlot> slots;
    slots.push_back(strategy::RunnerSlot{"slot_a", std::move(sa_own), {}, {}});
    slots.push_back(strategy::RunnerSlot{"slot_b", std::move(sb_own), {}, {}});
    strategy::Runner r(ds, rv, std::move(slots), {}, [] { return Hour(5); });
    ASSERT_OK(r.Begin());

    types::OrderRequest btc;
    btc.symbol = "BTC/USD";
    btc.type = OrderType::kLimit;
    btc.quantity = D("1");
    btc.limit_price = D("1000");

    // Slot b may not place on slot a's symbol: refused before the venue.
    const int attempts = rv->attempts;
    auto foreign = sb->saved_ctx->Venue().PlaceOrder(btc);
    ASSERT_FALSE(foreign);
    EXPECT_EQ(foreign.error().category, ErrorCategory::kRejected);
    EXPECT_EQ(rv->attempts, attempts);

    auto own = sa->saved_ctx->Venue().PlaceOrder(btc);
    ASSERT_OK(own);
    types::OrderStatus own_status;
    own_status.order_id = own->order_id;
    own_status.symbol = "BTC/USD";
    own_status.state = types::OrderState::kNew;
    rv->order_states[own->order_id] = own_status;

    // Slot b can neither cancel nor read it.
    auto cancel = sb->saved_ctx->Venue().CancelOrder(own->order_id);
    ASSERT_FALSE(cancel);
    EXPECT_EQ(cancel.error().category, ErrorCategory::kNotFound);
    EXPECT_TRUE(rv->cancels.empty());
    auto read = sb->saved_ctx->Venue().GetOrder(own->order_id);
    ASSERT_FALSE(read);
    EXPECT_EQ(read.error().category, ErrorCategory::kNotFound);
    ASSERT_OK(sa->saved_ctx->Venue().GetOrder(own->order_id));

    // Each slot's own reserve, B_self = R_i(Q), for SpotBook.
    auto ra = sa->saved_ctx->OwnBuyReserve("USD");
    auto rb = sb->saved_ctx->OwnBuyReserve("USD");
    ASSERT_OK(ra);
    ASSERT_OK(rb);
    EXPECT_EQ(*ra, D("1000"));
    EXPECT_EQ(*rb, D("0"));

    // Fills and positions: each slot sees its own symbols only.
    types::Fill fa;
    fa.fill_id = "fa";
    fa.symbol = "BTC/USD";
    fa.time = Hour(5);
    types::Fill fb = fa;
    fb.fill_id = "fb";
    fb.symbol = "ETH/USD";
    rv->fills = {fa, fb};
    rv->positions = {types::Position{"BTC/USD", D("1"), D("300"), {}},
                     types::Position{"ETH/USD", D("2"), D("300"), {}}};
    auto fills_b = sb->saved_ctx->Venue().GetFills(Hour(0));
    ASSERT_OK(fills_b);
    for (const auto& f : *fills_b) {
        EXPECT_EQ(f.symbol, "ETH/USD");
    }
    auto pos_b = sb->saved_ctx->Venue().GetPositions();
    ASSERT_OK(pos_b);
    ASSERT_EQ(pos_b->size(), 1u);
    EXPECT_EQ((*pos_b)[0].symbol, "ETH/USD");

    // Slot a throws: its venue refuses from then on, slot b still trades.
    sa->on_bar = [](strategy::Context&, const types::Symbol&, Timeframe,
                    const types::Bar&) { throw std::runtime_error("boom"); };
    ds->EmitBar("BTC/USD", Timeframe::kH1, BarAt(5));
    r.Drain();
    auto halted = sa->saved_ctx->Venue().PlaceOrder(btc);
    ASSERT_FALSE(halted);
    EXPECT_NE(halted.error().message.find("halted"), std::string::npos);
    types::OrderRequest eth = btc;
    eth.symbol = "ETH/USD";
    EXPECT_TRUE(sb->saved_ctx->Venue().PlaceOrder(eth).has_value());
    r.End();
}

// A market buy no price is known for reserves the whole quote asset until it
// resolves, instead of nothing, so no slot spends cash it may need.
TEST(RunnerTestMultiSlot, UnpricedMarketBuyHoldsBackItsQuoteAsset) {
    using kestrel::testing::D;
    auto ds = std::make_shared<MultiSlotDataSource>();  // no bars: no price
    auto rv = std::make_shared<RecordingVenue>();
    rv->balances = {types::Balance{"USD", D("10000"), D("10000"), D("0")}};

    Requirements req_a;
    req_a.symbols = {"BTC/USD"};
    req_a.bar_timeframes = {Timeframe::kH1};
    Requirements req_b = req_a;
    req_b.symbols = {"ETH/USD"};
    auto sa_own = std::make_unique<ProbeSlotStrategy>("sa", req_a);
    auto sb_own = std::make_unique<ProbeSlotStrategy>("sb", req_b);
    auto* sa = sa_own.get();
    auto* sb = sb_own.get();
    std::vector<strategy::RunnerSlot> slots;
    slots.push_back(strategy::RunnerSlot{"slot_a", std::move(sa_own), {}, {}});
    slots.push_back(strategy::RunnerSlot{"slot_b", std::move(sb_own), {}, {}});
    strategy::Runner r(ds, rv, std::move(slots), {}, [] { return Hour(5); });
    ASSERT_OK(r.Begin());

    types::OrderRequest mkt;
    mkt.symbol = "BTC/USD";
    mkt.type = OrderType::kMarket;
    mkt.quantity = D("1");
    ASSERT_OK(sa->saved_ctx->Venue().PlaceOrder(mkt));  // acked kNew

    auto bals = sb->saved_ctx->Venue().GetBalances();
    ASSERT_OK(bals);
    ASSERT_EQ(bals->size(), 1u);
    EXPECT_EQ((*bals)[0].available, D("0"));
    EXPECT_EQ((*bals)[0].locked, D("10000"));
    auto own = sa->saved_ctx->OwnBuyReserve("USD");
    ASSERT_FALSE(own);
    EXPECT_EQ(own.error().category, ErrorCategory::kNotFound);
    auto other = sb->saved_ctx->OwnBuyReserve("USD");
    ASSERT_OK(other);
    EXPECT_EQ(*other, D("0"));
    r.End();
}

TEST(RunnerTestMultiSlot, ReservedCashOverlayAcrossOrderTypesPaperAndShorts) {
    using kestrel::testing::D;

    // 1. Non-locking venue: kLimit, kStop, buy OCO, deferred kMarket,
    // immediate kFilled kMarket exclusion, and unanswered buy placement.
    {
        auto ds = std::make_shared<MultiSlotDataSource>();
        types::Bar b300 = BarAt(4);
        b300.open = b300.high = b300.low = b300.close = D("300");
        ds->history = {b300};

        auto rv = std::make_shared<RecordingVenue>();
        rv->oco = true;
        rv->balances = {types::Balance{"USD", D("10000"), D("10000"), D("0")}};

        Requirements req_a;
        req_a.symbols = {"BTC/USD"};
        req_a.bar_timeframes = {Timeframe::kH1};
        req_a.warmup_bars = 1;
        Requirements req_b;
        req_b.symbols = {"ETH/USD"};
        req_b.bar_timeframes = {Timeframe::kH1};
        req_b.warmup_bars = 1;
        Requirements req_c;
        req_c.symbols = {"SOL/USD"};
        req_c.bar_timeframes = {Timeframe::kH1};
        req_c.warmup_bars = 1;

        auto sa_own = std::make_unique<ProbeSlotStrategy>("sa", req_a);
        auto sb_own = std::make_unique<ProbeSlotStrategy>("sb", req_b);
        auto sc_own = std::make_unique<ProbeSlotStrategy>("sc", req_c);
        auto* sa = sa_own.get();
        auto* sb = sb_own.get();
        auto* sc = sc_own.get();

        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(
            strategy::RunnerSlot{"slot_a", std::move(sa_own), {}, {}});
        slots.push_back(
            strategy::RunnerSlot{"slot_b", std::move(sb_own), {}, {}});
        slots.push_back(
            strategy::RunnerSlot{"slot_c", std::move(sc_own), {}, {}});

        strategy::Runner r(ds, rv, std::move(slots), {},
                           [] { return Hour(5); });
        ASSERT_OK(r.Begin());

        auto check_usd = [&](strategy::Context* ctx, const char* exp_avail,
                             const char* exp_locked, const char* exp_total) {
            auto bals = ctx->Venue().GetBalances();
            ASSERT_OK(bals);
            ASSERT_EQ(bals->size(), 1u);
            EXPECT_EQ((*bals)[0].available, D(exp_avail));
            EXPECT_EQ((*bals)[0].locked, D(exp_locked));
            EXPECT_EQ((*bals)[0].total, D(exp_total));
        };

        // Limit buy 1 BTC @ 1000 -> R = 1000.
        types::OrderRequest lim;
        lim.symbol = "BTC/USD";
        lim.side = Side::kBuy;
        lim.type = OrderType::kLimit;
        lim.quantity = D("1");
        lim.limit_price = D("1000");
        ASSERT_OK(sa->saved_ctx->Venue().PlaceOrder(lim));
        check_usd(sa->saved_ctx, "9000", "1000", "10000");
        check_usd(sb->saved_ctx, "9000", "1000", "10000");

        // Stop buy 2 ETH @ 500 -> R += 1000 => 2000.
        types::OrderRequest stp;
        stp.symbol = "ETH/USD";
        stp.side = Side::kBuy;
        stp.type = OrderType::kStop;
        stp.quantity = D("2");
        stp.stop_price = D("500");
        ASSERT_OK(sb->saved_ctx->Venue().PlaceOrder(stp));
        check_usd(sa->saved_ctx, "8000", "2000", "10000");

        // Buy OCO 1 BTC (limit 900, stop 1200) -> reserves 1 * max(900, 1200)
        // = 1200 ONCE => R = 3200.
        types::OcoRequest oco;
        oco.symbol = "BTC/USD";
        oco.side = Side::kBuy;
        oco.quantity = D("1");
        oco.limit_price = D("900");
        oco.stop_price = D("1200");
        ASSERT_OK(sa->saved_ctx->Venue().PlaceOco(oco));
        check_usd(sb->saved_ctx, "6800", "3200", "10000");

        // Deferred market buy 1 SOL (ack_state = kNew) at ref price 300 ->
        // R += 300 => 3500.
        types::OrderRequest mkt_def;
        mkt_def.symbol = "SOL/USD";
        mkt_def.side = Side::kBuy;
        mkt_def.type = OrderType::kMarket;
        mkt_def.quantity = D("1");
        ASSERT_OK(sc->saved_ctx->Venue().PlaceOrder(mkt_def));
        check_usd(sa->saved_ctx, "6500", "3500", "10000");

        // Immediate kFilled market buy -> excluded from R_all (venue already
        // deducted 200 from total/available).
        rv->ack_state = types::OrderState::kFilled;
        rv->balances = {types::Balance{"USD", D("9800"), D("9800"), D("0")}};
        ASSERT_OK(sc->saved_ctx->Venue().PlaceOrder(mkt_def));
        rv->ack_state = types::OrderState::kNew;
        check_usd(sa->saved_ctx, "6300", "3500", "9800");

        // Unanswered limit buy (kTimeout -> MayHaveTakenEffect) 1 ETH @ 400 ->
        // R += 400 => 3900, available = 9800 - 3900 = 5900.
        rv->reject_category = ErrorCategory::kTimeout;
        types::OrderRequest unans;
        unans.symbol = "ETH/USD";
        unans.side = Side::kBuy;
        unans.type = OrderType::kLimit;
        unans.quantity = D("1");
        unans.limit_price = D("400");
        EXPECT_FALSE(sb->saved_ctx->Venue().PlaceOrder(unans).has_value());
        rv->reject_category.reset();
        check_usd(sa->saved_ctx, "5900", "3900", "9800");

        r.End();
    }

    // 2. PaperTradingVenue non-double-subtraction.
    {
        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->history = {BarAt(4)};
        trading::PaperOptions popts;
        popts.initial_balances = {{"USD", D("10000")}};
        auto paper = std::make_shared<trading::PaperTradingVenue>(ds, popts);
        types::Quote q_btc;
        q_btc.symbol = "BTC/USD";
        q_btc.bid = D("100");
        q_btc.ask = D("101");
        paper->OnQuote(q_btc);

        Requirements req_a;
        req_a.symbols = {"BTC/USD"};
        req_a.bar_timeframes = {Timeframe::kH1};
        req_a.warmup_bars = 1;
        Requirements req_b;
        req_b.symbols = {"ETH/USD"};
        req_b.bar_timeframes = {Timeframe::kH1};
        req_b.warmup_bars = 1;

        auto sa_own = std::make_unique<ProbeSlotStrategy>("sa", req_a);
        auto sb_own = std::make_unique<ProbeSlotStrategy>("sb", req_b);
        auto* sa = sa_own.get();
        auto* sb = sb_own.get();
        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(
            strategy::RunnerSlot{"a", std::move(sa_own), {}, {}});
        slots.push_back(
            strategy::RunnerSlot{"b", std::move(sb_own), {}, {}});

        strategy::Runner r(ds, paper, std::move(slots), {},
                           [] { return Hour(5); });
        ASSERT_OK(r.Begin());

        types::OrderRequest lim;
        lim.symbol = "BTC/USD";
        lim.side = Side::kBuy;
        lim.type = OrderType::kLimit;
        lim.quantity = D("10");
        lim.limit_price = D("90");  // Paper locks 900 immediately
        ASSERT_OK(sa->saved_ctx->Venue().PlaceOrder(lim));

        auto bals = sb->saved_ctx->Venue().GetBalances();
        ASSERT_OK(bals);
        auto usd = std::ranges::find(*bals, "USD", &types::Balance::asset);
        ASSERT_NE(usd, bals->end());
        EXPECT_EQ(usd->total, D("10000"));
        // Paper locks 900 + 40 bps fee = 903.60 -> available = 9096.40;
        // overlay computes min(9096.40, 10000 - 900) = 9096.40 (no double
        // subtraction).
        EXPECT_EQ(usd->available, D("9096.4"));
        EXPECT_EQ(usd->locked, D("903.6"));
        r.End();
    }

    // 3. Short-cover exclusion when allow_short = true.
    {
        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->history = {BarAt(4)};
        auto rv = std::make_shared<RecordingVenue>();
        rv->positions = {types::Position{"AAPL", D("-3"), D("100"), D("0")}};
        rv->balances = {types::Balance{"USD", D("10000"), D("10000"), D("0")}};

        Requirements req_a;
        req_a.symbols = {"AAPL"};
        req_a.bar_timeframes = {Timeframe::kH1};
        req_a.warmup_bars = 1;
        auto sa_own = std::make_unique<ProbeSlotStrategy>("sa", req_a);
        auto* sa = sa_own.get();

        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(
            strategy::RunnerSlot{"aapl", std::move(sa_own), {}, {}});
        strategy::RunnerOptions opts;
        trading::RiskLimits rlim;
        rlim.shorts = true;
        opts.risk = rlim;

        strategy::Runner r(ds, rv, std::move(slots), opts,
                           [] { return Hour(5); });
        ASSERT_OK(r.Begin());

        // Buy stop for 2 AAPL @ 110 covers 2 of the -3 short -> reserves 0.
        types::OrderRequest cover;
        cover.symbol = "AAPL";
        cover.side = Side::kBuy;
        cover.type = OrderType::kStop;
        cover.quantity = D("2");
        cover.stop_price = D("110");
        ASSERT_OK(sa->saved_ctx->Venue().PlaceOrder(cover));
        auto bals1 = sa->saved_ctx->Venue().GetBalances();
        ASSERT_OK(bals1);
        EXPECT_EQ((*bals1)[0].available, D("10000"));

        // Buy limit for 3 AAPL @ 90: 1 covers remaining short, 2 excess ->
        // reserves 2 * 90 = 180.
        types::OrderRequest flip;
        flip.symbol = "AAPL";
        flip.side = Side::kBuy;
        flip.type = OrderType::kLimit;
        flip.quantity = D("3");
        flip.limit_price = D("90");
        ASSERT_OK(sa->saved_ctx->Venue().PlaceOrder(flip));
        auto bals2 = sa->saved_ctx->Venue().GetBalances();
        ASSERT_OK(bals2);
        EXPECT_EQ((*bals2)[0].available, D("9820"));
        EXPECT_EQ((*bals2)[0].locked, D("180"));
        r.End();
    }

    // 4. FIFO short-cover room order regardless of lexicographic order_id
    // ("order-10" placed first @ 120, "order-2" placed second @ 90).
    {
        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->history = {BarAt(4)};
        auto rv = std::make_shared<RecordingVenue>();
        rv->positions = {types::Position{"AAPL", D("-2"), D("100"), D("0")}};
        rv->balances = {types::Balance{"USD", D("10000"), D("10000"), D("0")}};

        Requirements req_a;
        req_a.symbols = {"AAPL"};
        req_a.bar_timeframes = {Timeframe::kH1};
        req_a.warmup_bars = 1;
        auto sa_own = std::make_unique<ProbeSlotStrategy>("sa", req_a);
        auto* sa = sa_own.get();

        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(
            strategy::RunnerSlot{"aapl", std::move(sa_own), {}, {}});
        strategy::RunnerOptions opts;
        trading::RiskLimits rlim;
        rlim.shorts = true;
        opts.risk = rlim;

        strategy::Runner r(ds, rv, std::move(slots), opts,
                           [] { return Hour(5); });
        ASSERT_OK(r.Begin());

        rv->ack_override = types::OrderAcknowledgement{
            "order-10", "", types::OrderState::kNew, Hour(5)};
        types::OrderRequest first_cover;
        first_cover.symbol = "AAPL";
        first_cover.side = Side::kBuy;
        first_cover.type = OrderType::kStop;
        first_cover.quantity = D("2");
        first_cover.stop_price = D("120");
        ASSERT_OK(sa->saved_ctx->Venue().PlaceOrder(first_cover));

        rv->ack_override = types::OrderAcknowledgement{
            "order-2", "", types::OrderState::kNew, Hour(5)};
        types::OrderRequest second_excess;
        second_excess.symbol = "AAPL";
        second_excess.side = Side::kBuy;
        second_excess.type = OrderType::kLimit;
        second_excess.quantity = D("2");
        second_excess.limit_price = D("90");
        ASSERT_OK(sa->saved_ctx->Venue().PlaceOrder(second_excess));
        rv->ack_override.reset();

        // FIFO: "order-10" consumes the 2-share short cover room; "order-2"
        // reserves 2 * 90 = 180 (NOT 2 * 120 = 240).
        auto bals = sa->saved_ctx->Venue().GetBalances();
        ASSERT_OK(bals);
        EXPECT_EQ((*bals)[0].available, D("9820"));
        EXPECT_EQ((*bals)[0].locked, D("180"));
        r.End();
    }

    // 5. Same-hook CancelOrder on single buy and buy OCO immediately releases
    // ReservedQuoteCash() before Drain(), ignores stale kPartiallyFilled push,
    // and still delivers OnOrderUpdate(kCancelled) on Drain().
    {
        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->history = {BarAt(4)};
        auto rv = std::make_shared<RecordingVenue>();
        rv->oco = true;
        rv->pushes = true;
        rv->cancel_result = trading::CancelOutcome::kCancelled;
        rv->balances = {types::Balance{"USD", D("10000"), D("10000"), D("0")}};

        Requirements req_a;
        req_a.symbols = {"BTC/USD"};
        req_a.bar_timeframes = {Timeframe::kH1};
        req_a.warmup_bars = 1;
        auto sa_own = std::make_unique<ProbeSlotStrategy>("sa", req_a);
        auto* sa = sa_own.get();

        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(
            strategy::RunnerSlot{"btc", std::move(sa_own), {}, {}});
        strategy::Runner r(ds, rv, std::move(slots), {},
                           [] { return Hour(5); });
        ASSERT_OK(r.Begin());

        types::OrderRequest buy;
        buy.symbol = "BTC/USD";
        buy.side = Side::kBuy;
        buy.type = OrderType::kStop;
        buy.quantity = D("2");
        buy.stop_price = D("500");
        auto buy_ack = sa->saved_ctx->Venue().PlaceOrder(buy);
        ASSERT_OK(buy_ack);

        types::OcoRequest oco;
        oco.symbol = "BTC/USD";
        oco.side = Side::kBuy;
        oco.quantity = D("1");
        oco.limit_price = D("900");
        oco.stop_price = D("1200");
        auto oco_ack = sa->saved_ctx->Venue().PlaceOco(oco);
        ASSERT_OK(oco_ack);

        auto before = sa->saved_ctx->Venue().GetBalances();
        ASSERT_OK(before);
        EXPECT_EQ((*before)[0].available, D("7800"));

        // Cancel single buy -> immediately releases 1000 before Drain()!
        ASSERT_OK(sa->saved_ctx->Venue().CancelOrder(buy_ack->order_id));
        auto mid = sa->saved_ctx->Venue().GetBalances();
        ASSERT_OK(mid);
        EXPECT_EQ((*mid)[0].available, D("8800"));

        // Cancel ONE leg of buy OCO -> immediately releases BOTH legs (1200)!
        ASSERT_OK(sa->saved_ctx->Venue().CancelOrder(oco_ack->limit.order_id));
        auto after = sa->saved_ctx->Venue().GetBalances();
        ASSERT_OK(after);
        EXPECT_EQ((*after)[0].available, D("10000"));
        EXPECT_EQ((*after)[0].locked, D("0"));

        // Stale out-of-order kPartiallyFilled push cannot re-reserve cancelled
        // order, and terminal kCancelled still delivers to OnOrderUpdate!
        types::OrderStatus stale;
        stale.order_id = buy_ack->order_id;
        stale.symbol = "BTC/USD";
        stale.side = Side::kBuy;
        stale.type = OrderType::kStop;
        stale.quantity = D("2");
        stale.filled_quantity = D("0.5");
        stale.stop_price = D("500");
        stale.state = types::OrderState::kPartiallyFilled;
        rv->Push(trading::ExecutionUpdate{.order = stale});
        EXPECT_TRUE(r.Drain());
        auto after_stale = sa->saved_ctx->Venue().GetBalances();
        ASSERT_OK(after_stale);
        EXPECT_EQ((*after_stale)[0].available, D("10000"));

        types::OrderStatus c1 = stale;
        c1.state = types::OrderState::kCancelled;
        types::OrderStatus c2;
        c2.order_id = oco_ack->limit.order_id;
        c2.symbol = "BTC/USD";
        c2.state = types::OrderState::kCancelled;
        types::OrderStatus c3;
        c3.order_id = oco_ack->stop.order_id;
        c3.symbol = "BTC/USD";
        c3.state = types::OrderState::kCancelled;
        rv->order_states[c1.order_id] = c1;
        rv->order_states[c2.order_id] = c2;
        rv->order_states[c3.order_id] = c3;
        EXPECT_TRUE(r.Drain());

        const bool saw_c1 = std::ranges::any_of(
            sa->updates_seen, [&](const auto& u) {
                return u.first == buy_ack->order_id &&
                       u.second == types::OrderState::kCancelled;
            });
        const bool saw_c2 = std::ranges::any_of(
            sa->updates_seen, [&](const auto& u) {
                return u.first == oco_ack->limit.order_id &&
                       u.second == types::OrderState::kCancelled;
            });
        EXPECT_TRUE(saw_c1);
        EXPECT_TRUE(saw_c2);
        r.End();
    }
}

TEST(RunnerTestMultiSlot, ScopedVenueContextIsolationBarsStateAndLogs) {
    using kestrel::testing::D;
    using kestrel::testing::FakeTradeLog;

    auto ds = std::make_shared<MultiSlotDataSource>();
    for (int h = 0; h <= 10; ++h) {
        ds->history.push_back(BarAt(h));
    }
    auto rv = std::make_shared<RecordingVenue>();
    rv->cancel_result = trading::CancelOutcome::kCancelled;

    auto backing_state = std::make_shared<InMemoryStateStore>();
    auto log_spy = std::make_shared<FakeTradeLog>();
    log_spy->run_id = 41;
    auto log_qqq = std::make_shared<FakeTradeLog>();
    log_qqq->run_id = 42;
    auto log_iwm = std::make_shared<FakeTradeLog>();
    log_iwm->run_id = 43;

    Requirements req_spy;
    req_spy.symbols = {"SPY"};
    req_spy.bar_timeframes = {Timeframe::kH1};
    req_spy.warmup_bars = 2;
    req_spy.state = true;

    Requirements req_qqq;
    req_qqq.symbols = {"QQQ"};
    req_qqq.bar_timeframes = {Timeframe::kH1};
    req_qqq.warmup_bars = 5;
    req_qqq.state = true;

    Requirements req_multi;
    req_multi.symbols = {"IWM", "TLT"};
    req_multi.bar_timeframes = {Timeframe::kH1};
    req_multi.warmup_bars = 3;
    req_multi.state = false;

    auto s_spy_own = std::make_unique<ProbeSlotStrategy>("mr", req_spy);
    auto s_qqq_own = std::make_unique<ProbeSlotStrategy>("mr", req_qqq);
    auto s_mul_own = std::make_unique<ProbeSlotStrategy>("te", req_multi);
    auto* s_spy = s_spy_own.get();
    auto* s_qqq = s_qqq_own.get();
    auto* s_mul = s_mul_own.get();

    std::vector<strategy::RunnerSlot> slots;
    slots.push_back(
        strategy::RunnerSlot{"spy_mr", std::move(s_spy_own), {}, log_spy});
    slots.push_back(
        strategy::RunnerSlot{"qqq_mr", std::move(s_qqq_own), {}, log_qqq});
    slots.push_back(
        strategy::RunnerSlot{"", std::move(s_mul_own), {}, log_iwm});

    strategy::RunnerOptions opts;
    opts.state_store = backing_state;
    opts.log = strategy::LogContext("base").With("mode", "live");

    strategy::Runner r(ds, rv, std::move(slots), opts,
                       [] { return Hour(6); });
    ASSERT_OK(r.Begin());

    // LogContext per slot: single-symbol adds symbol=<S>, multi-symbol omits.
    EXPECT_EQ(s_spy->log_prefix_on_start, "spy_mr mode=live symbol=SPY");
    EXPECT_EQ(s_qqq->log_prefix_on_start, "qqq_mr mode=live symbol=QQQ");
    EXPECT_EQ(s_mul->log_prefix_on_start, "te mode=live");

    // Bars clamped per slot warmup_bars.
    EXPECT_EQ(s_spy->saved_ctx->Bars("SPY", Timeframe::kH1).size(), 2u);
    EXPECT_EQ(s_qqq->saved_ctx->Bars("QQQ", Timeframe::kH1).size(), 5u);
    EXPECT_EQ(s_mul->saved_ctx->Bars("IWM", Timeframe::kH1).size(), 3u);

    ds->EmitBar("SPY", Timeframe::kH1, BarAt(6));
    ds->EmitBar("QQQ", Timeframe::kH1, BarAt(6));
    ds->EmitBar("IWM", Timeframe::kH1, BarAt(6));
    EXPECT_TRUE(r.Drain());
    EXPECT_EQ(s_spy->last_window_size, 2u);
    EXPECT_EQ(s_qqq->last_window_size, 5u);
    EXPECT_EQ(s_mul->last_window_size, 3u);

    // ScopedStateStore("slot/<label>/") for state=true; nullptr when false.
    ASSERT_NE(s_spy->saved_ctx->State(), nullptr);
    ASSERT_NE(s_qqq->saved_ctx->State(), nullptr);
    EXPECT_EQ(s_mul->saved_ctx->State(), nullptr);
    ASSERT_OK(s_spy->saved_ctx->State()->Save("mr/state", "spy-v1"));
    ASSERT_OK(s_qqq->saved_ctx->State()->Save("mr/state", "qqq-v1"));
    EXPECT_EQ(backing_state->kv["slot/spy_mr/mr/state"], "spy-v1");
    EXPECT_EQ(backing_state->kv["slot/qqq_mr/mr/state"], "qqq-v1");

    // ScopedVenue client_order_id stamping & OwnsClientOrderId.
    types::OrderRequest o_spy;
    o_spy.symbol = "SPY";
    o_spy.side = Side::kBuy;
    o_spy.type = OrderType::kLimit;
    o_spy.quantity = D("10");
    o_spy.limit_price = D("100");
    auto ack_spy = s_spy->saved_ctx->Venue().PlaceOrder(o_spy);
    ASSERT_OK(ack_spy);
    EXPECT_TRUE(ack_spy->client_order_id.starts_with("kst-41-"))
        << ack_spy->client_order_id;

    types::OrderRequest o_qqq = o_spy;
    o_qqq.symbol = "QQQ";
    auto ack_qqq = s_qqq->saved_ctx->Venue().PlaceOrder(o_qqq);
    ASSERT_OK(ack_qqq);
    EXPECT_TRUE(ack_qqq->client_order_id.starts_with("kst-42-"))
        << ack_qqq->client_order_id;

    EXPECT_TRUE(
        s_spy->saved_ctx->Venue().OwnsClientOrderId(ack_spy->client_order_id));
    EXPECT_TRUE(
        s_spy->saved_ctx->Venue().OwnsClientOrderId(ack_qqq->client_order_id));

    // ScopedVenue GetOpenOrders() filtering and CancelAll() scoping.
    types::OrderStatus st_spy;
    st_spy.order_id = ack_spy->order_id;
    st_spy.symbol = "SPY";
    st_spy.state = types::OrderState::kNew;
    types::OrderStatus st_qqq;
    st_qqq.order_id = ack_qqq->order_id;
    st_qqq.symbol = "QQQ";
    st_qqq.state = types::OrderState::kNew;
    rv->open_orders = {st_spy, st_qqq};

    auto open_spy = s_spy->saved_ctx->Venue().GetOpenOrders();
    ASSERT_OK(open_spy);
    ASSERT_EQ(open_spy->size(), 1u);
    EXPECT_EQ((*open_spy)[0].order_id, ack_spy->order_id);

    const int cancel_all_before = rv->cancel_all_calls;
    auto cancelled_spy = s_spy->saved_ctx->Venue().CancelAll();
    ASSERT_OK(cancelled_spy);
    EXPECT_EQ(rv->cancel_all_calls, cancel_all_before);
    EXPECT_EQ(*cancelled_spy, (std::vector<std::string>{ack_spy->order_id}));
    EXPECT_EQ(rv->cancels, (std::vector<std::string>{ack_spy->order_id}));

    r.End();

    // ScopedVenue::CancelAll() attempts every owned order even when an earlier
    // owned order's CancelOrder fails, and ScopedVenue stamps client_order_id
    // via dynamic_cast even if a mock venue reports Name() == "binanceus".
    {
        class PartialFailVenue : public RecordingVenue {
           public:
            PartialFailVenue() : RecordingVenue("binanceus") {}
            std::set<std::string> fail_cancel_ids;
            types::Result<trading::CancelOutcome> CancelOrder(
                const std::string& id) override {
                cancels.push_back(id);
                if (fail_cancel_ids.contains(id)) {
                    return types::MakeError(ErrorCategory::kNetwork,
                                            "cancel timeout");
                }
                return trading::CancelOutcome::kCancelled;
            }
        };

        auto pfv = std::make_shared<PartialFailVenue>();
        auto p_log = std::make_shared<FakeTradeLog>();
        p_log->run_id = 77;
        auto s_a_own = std::make_unique<ProbeSlotStrategy>("mr", req_spy);
        auto s_b_own = std::make_unique<ProbeSlotStrategy>("mr", req_qqq);
        auto* s_a = s_a_own.get();

        std::vector<strategy::RunnerSlot> pslots;
        pslots.push_back(
            strategy::RunnerSlot{"spy_s", std::move(s_a_own), {}, p_log});
        pslots.push_back(
            strategy::RunnerSlot{"qqq_s", std::move(s_b_own), {}, {}});
        strategy::Runner pr(ds, pfv, std::move(pslots), {},
                            [] { return Hour(6); });
        ASSERT_OK(pr.Begin());

        auto a1 = s_a->saved_ctx->Venue().PlaceOrder(o_spy);
        ASSERT_OK(a1);
        EXPECT_TRUE(a1->client_order_id.starts_with("kst-77-"))
            << a1->client_order_id;
        auto a2 = s_a->saved_ctx->Venue().PlaceOrder(o_spy);
        ASSERT_OK(a2);

        types::OrderStatus os1;
        os1.order_id = a1->order_id;
        os1.symbol = "SPY";
        os1.state = types::OrderState::kNew;
        types::OrderStatus os2;
        os2.order_id = a2->order_id;
        os2.symbol = "SPY";
        os2.state = types::OrderState::kNew;
        types::OrderStatus osq;
        osq.order_id = "qqq-1";
        osq.symbol = "QQQ";
        osq.state = types::OrderState::kNew;
        pfv->open_orders = {os1, osq, os2};
        pfv->fail_cancel_ids.insert(a1->order_id);

        const auto cres = s_a->saved_ctx->Venue().CancelAll();
        ASSERT_FALSE(cres.has_value());
        EXPECT_EQ(cres.error().category, ErrorCategory::kNetwork);
        EXPECT_EQ(pfv->cancels,
                  (std::vector<std::string>{a1->order_id, a2->order_id}));
        pr.End();
    }
}

TEST(RunnerTestMultiSlot,
     MergedSubscriptionsRoutingTimersRecordersAndAdoption) {
    using kestrel::testing::D;
    using kestrel::testing::FakeTradeLog;
    using namespace std::chrono_literals;

    auto ds = std::make_shared<MultiSlotDataSource>();
    ds->hours = std::make_shared<types::MarketHours>(
        std::make_shared<MorningCalendar>(), false);
    for (int h = 0; h <= 4; ++h) {
        types::Bar b = BarAt(h);
        b.open = b.high = b.low = b.close = D("100");
        ds->history.push_back(b);
    }

    auto rv = std::make_shared<RecordingVenue>();
    rv->balances = {types::Balance{"BTC", D("2"), D("2"), D("0")},
                    types::Balance{"ETH", D("3"), D("3"), D("0")},
                    types::Balance{"USD", D("50000"), D("50000"), D("0")}};

    auto tlog0 = std::make_shared<FakeTradeLog>();
    tlog0->run_id = 51;
    auto tlog1 = std::make_shared<FakeTradeLog>();
    tlog1->run_id = 52;
    auto tlog2 = std::make_shared<FakeTradeLog>();
    tlog2->run_id = 53;

    Requirements req0;
    req0.symbols = {"BTC/USD"};
    req0.bar_timeframes = {Timeframe::kH1};
    req0.quotes = true;
    req0.warmup_bars = 1;
    req0.timer_interval = 10s;

    Requirements req1;
    req1.symbols = {"ETH/USD"};
    req1.bar_timeframes = {Timeframe::kH1};
    req1.quotes = false;
    req1.warmup_bars = 1;
    req1.timer_interval = 15s;

    Requirements req2;
    req2.symbols = {"SOL/USD"};
    req2.bar_timeframes = {Timeframe::kD1};
    req2.quotes = false;
    req2.warmup_bars = 0;
    req2.timer_interval = 10s;

    auto s0_own = std::make_unique<ProbeSlotStrategy>("s0", req0);
    auto s1_own = std::make_unique<ProbeSlotStrategy>("s1", req1);
    auto s2_own = std::make_unique<ProbeSlotStrategy>("s2", req2);
    auto* s0 = s0_own.get();
    auto* s1 = s1_own.get();
    auto* s2 = s2_own.get();

    // Both s0 and s1 adopt holdings; s0 places an order inside OnStart
    // (triggering BeforeOrder -> AdoptForGateSlot(0)), and s1's adoption must
    // STILL be counted once s1's OnStart completes!
    s0->adopted_positions = {{"BTC/USD", D("2")}};
    s1->adopted_positions = {{"ETH/USD", D("3")}};
    s0->on_start = [](strategy::Context& ctx) {
        types::OrderRequest buy;
        buy.symbol = "BTC/USD";
        buy.side = Side::kBuy;
        buy.type = OrderType::kLimit;
        buy.quantity = D("1");
        buy.limit_price = D("50");
        ASSERT_OK(ctx.Venue().PlaceOrder(buy));
    };

    std::vector<std::string> event_order;
    s0->on_timer = [&](strategy::Context&) { event_order.push_back("T0"); };
    s1->on_timer = [&](strategy::Context&) { event_order.push_back("T1"); };
    s2->on_timer = [&](strategy::Context&) { event_order.push_back("T2"); };
    s0->on_session_closing = [&](strategy::Context&, types::Timestamp) {
        event_order.push_back("C0");
    };
    s1->on_session_closing = [&](strategy::Context&, types::Timestamp) {
        event_order.push_back("C1");
    };
    s2->on_session_closing = [&](strategy::Context&, types::Timestamp) {
        event_order.push_back("C2");
    };

    trading::RiskLimits over0;
    over0.max_order_notional = D("200");  // Per-slot override without global!
    trading::RiskLimits over1;
    over1.max_order_notional = D("1000");

    std::vector<strategy::RunnerSlot> slots;
    slots.push_back(
        strategy::RunnerSlot{"btc_slot", std::move(s0_own), over0, tlog0});
    slots.push_back(
        strategy::RunnerSlot{"eth_slot", std::move(s1_own), over1, tlog1});
    slots.push_back(
        strategy::RunnerSlot{"sol_slot", std::move(s2_own), {}, tlog2});

    std::atomic<int> latency_drains{0};
    std::atomic<int> sync_calls{0};
    types::Timestamp now = Hour(4);
    strategy::RunnerOptions opts;
    opts.session_closing_lead = std::chrono::minutes(5);
    opts.latency_interval = 60s;
    opts.latency_source = [&] {
        ++latency_drains;
        return std::vector<types::EndpointLatency>{
            types::EndpointLatency{"GET /test", 1, 0, 100, 100, 100, 100}};
    };
    opts.account_sync_interval = 3600s;
    opts.account_sync = [&]() -> types::Result<types::FillSync> {
        ++sync_calls;
        return types::FillSync{now, now, 1, 1};
    };

    strategy::Runner r(ds, rv, std::move(slots), opts, [&] { return now; });
    ASSERT_NE(r.RiskGate(), nullptr);
    ASSERT_OK(r.Begin());

    // Merged StreamBars: 1 subscription for H1 ({BTC/USD, ETH/USD}) and 1 for
    // D1 ({SOL/USD}); 1 quote subscription across all 3 symbols.
    ASSERT_EQ(ds->bar_subs.size(), 2u);
    EXPECT_EQ(ds->bar_subs[0].timeframe, Timeframe::kH1);
    EXPECT_EQ(ds->bar_subs[0].symbols,
              (std::vector<std::string>{"BTC/USD", "ETH/USD"}));
    EXPECT_EQ(ds->bar_subs[1].timeframe, Timeframe::kD1);
    EXPECT_EQ(ds->bar_subs[1].symbols, (std::vector<std::string>{"SOL/USD"}));
    ASSERT_EQ(ds->quote_subs.size(), 1u);

    // Per-slot RiskGate override enforced: >200 rejected on BTC/USD, 500
    // allowed on ETH/USD.
    types::OrderRequest big_btc;
    big_btc.symbol = "BTC/USD";
    big_btc.side = Side::kBuy;
    big_btc.type = OrderType::kLimit;
    big_btc.quantity = D("3");
    big_btc.limit_price = D("100");
    EXPECT_FALSE(s0->saved_ctx->Venue().PlaceOrder(big_btc).has_value());

    types::OrderRequest ok_eth = big_btc;
    ok_eth.symbol = "ETH/USD";
    ok_eth.quantity = D("5");
    auto eth_ack = s1->saved_ctx->Venue().PlaceOrder(ok_eth);
    ASSERT_OK(eth_ack);

    // Verify s1's AdoptedPositions(3 ETH) was ALSO adopted by RiskGate: halt
    // gate and verify selling 3 ETH is permitted as position-reducing!
    ASSERT_OK(r.RiskGate()->Halt("check-adoption"));
    types::OrderRequest sell_adopted_eth;
    sell_adopted_eth.symbol = "ETH/USD";
    sell_adopted_eth.side = Side::kSell;
    sell_adopted_eth.type = OrderType::kLimit;
    sell_adopted_eth.quantity = D("3");
    sell_adopted_eth.limit_price = D("100");
    EXPECT_TRUE(
        s1->saved_ctx->Venue().PlaceOrder(sell_adopted_eth).has_value());
    r.RiskGate()->Resume();

    // Selective OnQuote: quotes for BTC/USD and ETH/USD only trigger OnQuote
    // on s0 (quotes=true), never s1 (quotes=false).
    types::Quote q_btc;
    q_btc.symbol = "BTC/USD";
    q_btc.bid = D("100");
    q_btc.ask = D("100");
    types::Quote q_eth = q_btc;
    q_eth.symbol = "ETH/USD";
    ds->quote_callback(q_btc);
    ds->quote_callback(q_eth);
    EXPECT_TRUE(r.Drain());
    EXPECT_EQ(s0->quotes_seen, (std::vector<types::Symbol>{"BTC/USD"}));
    EXPECT_TRUE(s1->quotes_seen.empty());

    // Independent timers & declaration-order dispatch.
    EXPECT_EQ(r.NextTimer(), Hour(4) + 10s);
    now = Hour(4) + 10s;
    EXPECT_TRUE(r.Drain());
    EXPECT_EQ(event_order, (std::vector<std::string>{"T0", "T2"}));

    event_order.clear();
    now = Hour(4) + 15s;
    EXPECT_TRUE(r.Drain());
    EXPECT_EQ(event_order, (std::vector<std::string>{"T1"}));

    event_order.clear();
    now = Hour(4) + 30s;  // T0 (due 20s->40s), T1 (due 30s), T2 (due 20s->40s)
    EXPECT_TRUE(r.Drain());
    EXPECT_EQ(event_order, (std::vector<std::string>{"T0", "T1", "T2"}));

    // Session closing dispatches across slots in declaration order 0, 1, 2.
    event_order.clear();
    now = Hour(6) - std::chrono::minutes(5);
    EXPECT_TRUE(r.Drain());
    EXPECT_EQ(event_order,
              (std::vector<std::string>{"C0", "C1", "C2", "T0", "T1", "T2"}));

    // Fills and RecordedOrders route strictly to owning slot's TradeLog.
    types::Fill f_btc;
    f_btc.fill_id = "fill-btc-1";
    f_btc.order_id = "order-1";
    f_btc.symbol = "BTC/USD";
    f_btc.side = Side::kBuy;
    f_btc.quantity = D("1");
    f_btc.price = D("50");
    f_btc.time = Hour(4) + 1s;

    types::Fill f_eth = f_btc;
    f_eth.fill_id = "fill-eth-1";
    f_eth.order_id = eth_ack->order_id;
    f_eth.symbol = "ETH/USD";
    rv->fills = {f_btc, f_eth};
    EXPECT_TRUE(r.Drain());

    EXPECT_EQ(s0->fills_seen, (std::vector<std::string>{"fill-btc-1"}));
    EXPECT_EQ(s1->fills_seen, (std::vector<std::string>{"fill-eth-1"}));
    EXPECT_TRUE(s2->fills_seen.empty());

    r.End();

    ASSERT_EQ(tlog0->fills.size(), 1u);
    EXPECT_EQ(tlog0->fills[0].fill_id, "fill-btc-1");
    ASSERT_EQ(tlog1->fills.size(), 1u);
    EXPECT_EQ(tlog1->fills[0].fill_id, "fill-eth-1");
    EXPECT_TRUE(tlog2->fills.empty());

    ASSERT_EQ(tlog0->orders.size(), 1u);
    EXPECT_EQ(tlog0->orders[0].symbol, "BTC/USD");
    EXPECT_EQ(tlog0->orders[0].run_id, std::optional<std::int64_t>(51));
    ASSERT_EQ(tlog1->orders.size(), 2u);
    EXPECT_EQ(tlog1->orders[0].symbol, "ETH/USD");
    EXPECT_EQ(tlog1->orders[0].run_id, std::optional<std::int64_t>(52));

    // Coordinator-only latency drain & final account sync: written ONLY to
    // tlog0 (never duplicated across tlog1 / tlog2).
    EXPECT_EQ(latency_drains.load(), 2);  // 1 startup reset + 1 Finish window
    EXPECT_EQ(tlog0->latency.size(), 1u);
    EXPECT_TRUE(tlog1->latency.empty());
    EXPECT_TRUE(tlog2->latency.empty());
    EXPECT_EQ(sync_calls.load(), 1);
}

TEST(RunnerTestMultiSlot,
     OnStartFailFastAndRuntimeFaultIsolationAndBacktestLatch) {
    using kestrel::testing::D;
    using kestrel::testing::FakeTradeLog;
    using namespace std::chrono_literals;

    // 1. OnStart exception fails fast in Begin(), cancels earlier slot's open
    // entry orders while keeping protective stops, stops streams, and skips
    // OnStop.
    {
        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->history = {BarAt(4)};
        auto rv = std::make_shared<RecordingVenue>();
        rv->positions = {types::Position{"BTC/USD", D("1"), D("100"), D("0")}};
        rv->balances = {types::Balance{"USD", D("10000"), D("10000"), D("0")}};
        rv->cancel_result = trading::CancelOutcome::kCancelled;

        Requirements req0;
        req0.symbols = {"BTC/USD"};
        req0.bar_timeframes = {Timeframe::kH1};
        req0.warmup_bars = 1;
        Requirements req1 = req0;
        req1.symbols = {"ETH/USD"};

        Requirements req2 = req0;
        req2.symbols = {"SOL/USD"};

        auto s0_own = std::make_unique<ProbeSlotStrategy>("s0", req0);
        auto s1_own = std::make_unique<ProbeSlotStrategy>("s1", req1);
        auto s2_own = std::make_unique<ProbeSlotStrategy>("s2", req2);
        auto* s0 = s0_own.get();
        auto* s1 = s1_own.get();
        auto* s2 = s2_own.get();

        s0->on_start = [&](strategy::Context& ctx) {
            types::OrderRequest stop_sell;
            stop_sell.symbol = "BTC/USD";
            stop_sell.side = Side::kSell;
            stop_sell.type = OrderType::kStop;
            stop_sell.quantity = D("1");
            stop_sell.stop_price = D("90");
            auto stop_ack = ctx.Venue().PlaceOrder(stop_sell);
            ASSERT_OK(stop_ack);

            types::OrderRequest buy_entry;
            buy_entry.symbol = "BTC/USD";
            buy_entry.side = Side::kBuy;
            buy_entry.type = OrderType::kLimit;
            buy_entry.quantity = D("1");
            buy_entry.limit_price = D("80");
            auto entry_ack = ctx.Venue().PlaceOrder(buy_entry);
            ASSERT_OK(entry_ack);

            types::OrderStatus st_stop;
            st_stop.order_id = stop_ack->order_id;
            st_stop.symbol = "BTC/USD";
            st_stop.side = Side::kSell;
            st_stop.type = OrderType::kStop;
            st_stop.quantity = D("1");
            st_stop.stop_price = D("90");
            st_stop.state = types::OrderState::kNew;

            types::OrderStatus st_entry;
            st_entry.order_id = entry_ack->order_id;
            st_entry.symbol = "BTC/USD";
            st_entry.side = Side::kBuy;
            st_entry.type = OrderType::kLimit;
            st_entry.quantity = D("1");
            st_entry.limit_price = D("80");
            st_entry.state = types::OrderState::kNew;
            rv->open_orders = {st_stop, st_entry};
        };
        s1->on_start = [&](strategy::Context& ctx) {
            types::OrderRequest eth_buy;
            eth_buy.symbol = "ETH/USD";
            eth_buy.side = Side::kBuy;
            eth_buy.type = OrderType::kMarket;
            eth_buy.quantity = D("1");
            auto eth_ack = ctx.Venue().PlaceOrder(eth_buy);
            ASSERT_OK(eth_ack);

            types::Fill eth_fill;
            eth_fill.fill_id = "eth-init-fill";
            eth_fill.order_id = eth_ack->order_id;
            eth_fill.symbol = "ETH/USD";
            eth_fill.side = Side::kBuy;
            eth_fill.quantity = D("1");
            eth_fill.price = D("200");
            eth_fill.time = Hour(5);
            rv->fills.push_back(eth_fill);

            throw std::runtime_error("slot1 init boom");
        };

        auto tlog_init = std::make_shared<FakeTradeLog>();
        tlog_init->run_id = 59;
        auto tlog_throw = std::make_shared<FakeTradeLog>();
        tlog_throw->run_id = 60;
        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(
            strategy::RunnerSlot{"btc", std::move(s0_own), {}, tlog_init});
        slots.push_back(
            strategy::RunnerSlot{"eth", std::move(s1_own), {}, tlog_throw});
        slots.push_back(
            strategy::RunnerSlot{"sol", std::move(s2_own), {}, {}});

        strategy::Runner r(ds, rv, std::move(slots), {},
                           [] { return Hour(5); });
        const auto begun = r.Begin();
        ASSERT_FALSE(begun.has_value());
        EXPECT_EQ(begun.error().category, ErrorCategory::kInternal);
        // Entry order-2 cancelled; protective stop order-1 preserved!
        EXPECT_EQ(rv->cancels, (std::vector<std::string>{"order-2"}));
        EXPECT_GE(ds->stops.load(), 1);
        // Earlier slot's started RunRecorder flushed orders and finished!
        EXPECT_GE(tlog_init->orders.size(), 2u);
        EXPECT_TRUE(tlog_init->finished.has_value());
        // Throwing slot's fill is recorded in its TradeLog and finished, while
        // OnFill is NOT called on the throwing slot or unstarted slot!
        ASSERT_EQ(tlog_throw->fills.size(), 1u);
        EXPECT_EQ(tlog_throw->fills[0].fill_id, "eth-init-fill");
        EXPECT_TRUE(tlog_throw->finished.has_value());
        EXPECT_TRUE(s1->fills_seen.empty());
        EXPECT_TRUE(s2->fills_seen.empty());
        r.End();
        EXPECT_FALSE(s0->stopped);
        EXPECT_FALSE(s1->stopped);
        EXPECT_FALSE(s2->stopped);
    }

    // 2. Runtime fault isolation in multi-slot mode: faulted slot is halted on
    // RiskGate, its entry orders are cancelled (protective stops preserved),
    // its hooks/timer/OnStop stop firing, its recorder still records fills,
    // and sibling slots continue trading normally.
    {
        auto ds = std::make_shared<MultiSlotDataSource>();
        types::Bar b4 = BarAt(4);
        b4.open = b4.high = b4.low = b4.close = D("100");
        ds->history = {b4};

        auto rv = std::make_shared<RecordingVenue>();
        rv->positions = {types::Position{"BTC/USD", D("1"), D("100"), D("0")}};
        rv->balances = {types::Balance{"BTC", D("1"), D("1"), D("0")},
                        types::Balance{"ETH", D("0"), D("0"), D("0")},
                        types::Balance{"USD", D("10000"), D("10000"), D("0")}};
        rv->cancel_result = trading::CancelOutcome::kCancelled;

        auto tlog0 = std::make_shared<FakeTradeLog>();
        tlog0->run_id = 61;
        auto tlog1 = std::make_shared<FakeTradeLog>();
        tlog1->run_id = 62;

        Requirements req0;
        req0.symbols = {"BTC/USD"};
        req0.bar_timeframes = {Timeframe::kH1};
        req0.warmup_bars = 1;
        req0.timer_interval = 10s;
        Requirements req1;
        req1.symbols = {"ETH/USD"};
        req1.bar_timeframes = {Timeframe::kH1};
        req1.warmup_bars = 1;

        auto s0_own = std::make_unique<ProbeSlotStrategy>("s0", req0);
        auto s1_own = std::make_unique<ProbeSlotStrategy>("s1", req1);
        auto* s0 = s0_own.get();
        auto* s1 = s1_own.get();

        std::string btc_stop_id;
        std::string btc_entry_id;
        std::string eth_entry_id;

        s0->on_start = [&](strategy::Context& ctx) {
            types::OrderRequest stop_sell;
            stop_sell.symbol = "BTC/USD";
            stop_sell.side = Side::kSell;
            stop_sell.type = OrderType::kStop;
            stop_sell.quantity = D("1");
            stop_sell.stop_price = D("90");
            auto a1 = ctx.Venue().PlaceOrder(stop_sell);
            ASSERT_OK(a1);
            btc_stop_id = a1->order_id;

            types::OrderRequest buy_entry;
            buy_entry.symbol = "BTC/USD";
            buy_entry.side = Side::kBuy;
            buy_entry.type = OrderType::kLimit;
            buy_entry.quantity = D("1");
            buy_entry.limit_price = D("80");
            auto a2 = ctx.Venue().PlaceOrder(buy_entry);
            ASSERT_OK(a2);
            btc_entry_id = a2->order_id;
        };
        s1->on_start = [&](strategy::Context& ctx) {
            types::OrderRequest buy_eth;
            buy_eth.symbol = "ETH/USD";
            buy_eth.side = Side::kBuy;
            buy_eth.type = OrderType::kLimit;
            buy_eth.quantity = D("2");
            buy_eth.limit_price = D("50");
            auto a3 = ctx.Venue().PlaceOrder(buy_eth);
            ASSERT_OK(a3);
            eth_entry_id = a3->order_id;
        };

        s0->on_bar = [](strategy::Context&, const types::Symbol&, Timeframe,
                        const types::Bar&) {
            throw std::runtime_error("btc runtime crash");
        };
        s1->on_bar = [](strategy::Context& ctx, const types::Symbol&, Timeframe,
                        const types::Bar&) {
            types::OrderRequest buy;
            buy.symbol = "ETH/USD";
            buy.side = Side::kBuy;
            buy.type = OrderType::kLimit;
            buy.quantity = D("1");
            buy.limit_price = D("55");
            ASSERT_OK(ctx.Venue().PlaceOrder(buy));
        };

        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(
            strategy::RunnerSlot{"btc_s", std::move(s0_own), {}, tlog0});
        slots.push_back(
            strategy::RunnerSlot{"eth_s", std::move(s1_own), {}, tlog1});

        types::Timestamp now = Hour(5);
        strategy::RunnerOptions opts;
        opts.risk = trading::RiskLimits{};
        strategy::Runner r(ds, rv, std::move(slots), opts, [&] { return now; });
        ASSERT_OK(r.Begin());

        types::OrderStatus st1;
        st1.order_id = btc_stop_id;
        st1.symbol = "BTC/USD";
        st1.side = Side::kSell;
        st1.type = OrderType::kStop;
        st1.quantity = D("1");
        st1.stop_price = D("90");
        st1.state = types::OrderState::kNew;

        types::OrderStatus st2;
        st2.order_id = btc_entry_id;
        st2.symbol = "BTC/USD";
        st2.side = Side::kBuy;
        st2.type = OrderType::kLimit;
        st2.quantity = D("1");
        st2.limit_price = D("80");
        st2.state = types::OrderState::kNew;

        types::OrderStatus st3;
        st3.order_id = eth_entry_id;
        st3.symbol = "ETH/USD";
        st3.side = Side::kBuy;
        st3.type = OrderType::kLimit;
        st3.quantity = D("2");
        st3.limit_price = D("50");
        st3.state = types::OrderState::kNew;
        rv->open_orders = {st1, st2, st3};

        // BTC/USD bar throws -> faults ONLY btc_s!
        ds->EmitBar("BTC/USD", Timeframe::kH1, BarAt(5));
        EXPECT_TRUE(r.Drain());
        EXPECT_TRUE(r.RiskGate()->IsSymbolHalted("BTC/USD"));
        EXPECT_FALSE(r.RiskGate()->IsSymbolHalted("ETH/USD"));
        EXPECT_EQ(rv->cancels, (std::vector<std::string>{btc_entry_id}));
        EXPECT_EQ(r.NextTimer(), std::nullopt);  // btc_s timer cleared!

        // Further BTC/USD bars & timer advance do NOT call s0, while ETH/USD
        // keeps receiving bars and placing orders!
        now = Hour(5) + 20s;
        ds->EmitBar("BTC/USD", Timeframe::kH1, BarAt(6));
        ds->EmitBar("ETH/USD", Timeframe::kH1, BarAt(6));
        EXPECT_TRUE(r.Drain());
        EXPECT_EQ(s0->bars_seen.size(), 1u);
        EXPECT_EQ(s0->timers_seen, 0);
        EXPECT_EQ(s1->bars_seen.size(), 1u);

        // Resting protective stop on BTC/USD fills -> recorded in tlog0, s0
        // OnFill skipped!
        types::Fill stop_fill;
        stop_fill.fill_id = "btc-stop-fill";
        stop_fill.order_id = btc_stop_id;
        stop_fill.symbol = "BTC/USD";
        stop_fill.side = Side::kSell;
        stop_fill.quantity = D("1");
        stop_fill.price = D("90");
        stop_fill.time = Hour(5) + 5s;
        rv->fills = {stop_fill};
        EXPECT_TRUE(r.Drain());
        EXPECT_TRUE(s0->fills_seen.empty());

        r.End();
        EXPECT_FALSE(s0->stopped);
        EXPECT_TRUE(s1->stopped);
        ASSERT_EQ(tlog0->fills.size(), 1u);
        EXPECT_EQ(tlog0->fills[0].fill_id, "btc-stop-fill");
    }

    // 3. fail_on_hook_exception = true latches HookError() and stops Drain().
    {
        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->history = {BarAt(4)};
        auto rv = std::make_shared<RecordingVenue>();

        Requirements req0;
        req0.symbols = {"BTC/USD"};
        req0.bar_timeframes = {Timeframe::kH1};
        req0.warmup_bars = 1;
        Requirements req1 = req0;
        req1.symbols = {"ETH/USD"};

        auto s0_own = std::make_unique<ProbeSlotStrategy>("s0", req0);
        auto s1_own = std::make_unique<ProbeSlotStrategy>("s1", req1);
        auto* s0 = s0_own.get();
        auto* s1 = s1_own.get();
        s0->on_bar = [](strategy::Context&, const types::Symbol&, Timeframe,
                        const types::Bar&) {
            throw std::runtime_error("backtest boom");
        };

        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(
            strategy::RunnerSlot{"btc", std::move(s0_own), {}, {}});
        slots.push_back(
            strategy::RunnerSlot{"eth", std::move(s1_own), {}, {}});

        strategy::RunnerOptions opts;
        opts.fail_on_hook_exception = true;
        strategy::Runner r(ds, rv, std::move(slots), opts,
                           [] { return Hour(5); });
        ASSERT_OK(r.Begin());
        EXPECT_FALSE(r.HookError().has_value());

        ds->EmitBar("BTC/USD", Timeframe::kH1, BarAt(5));
        ds->EmitBar("ETH/USD", Timeframe::kH1, BarAt(5));
        EXPECT_FALSE(r.Drain());
        ASSERT_TRUE(r.HookError().has_value());
        EXPECT_EQ(r.HookError()->category, ErrorCategory::kInternal);
        // Drain stopped right after BTC/USD threw; ETH/USD bar did not run.
        EXPECT_TRUE(s1->bars_seen.empty());
        r.End();
    }

    // 4. fail_on_hook_exception = true stops DeliverPolled mid-fill-batch AND
    // makes Runner::Run() exit and return ErrorCategory::kInternal.
    {
        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->history = {BarAt(4)};
        auto rv = std::make_shared<RecordingVenue>();

        Requirements req0;
        req0.symbols = {"BTC/USD"};
        req0.bar_timeframes = {Timeframe::kH1};
        req0.warmup_bars = 1;
        Requirements req1 = req0;
        req1.symbols = {"ETH/USD"};

        auto s0_own = std::make_unique<ProbeSlotStrategy>("s0", req0);
        auto s1_own = std::make_unique<ProbeSlotStrategy>("s1", req1);
        auto* s0 = s0_own.get();
        auto* s1 = s1_own.get();
        s0->on_fill = [](strategy::Context&, const types::Fill&) {
            throw std::runtime_error("fill boom");
        };

        types::Fill f1;
        f1.fill_id = "f-1";
        f1.order_id = "o-1";
        f1.symbol = "BTC/USD";
        f1.side = Side::kBuy;
        f1.quantity = D("1");
        f1.price = D("100");
        f1.time = Hour(5) + 1s;

        types::Fill f2 = f1;
        f2.fill_id = "f-2";
        f2.order_id = "o-2";
        f2.symbol = "ETH/USD";
        f2.time = Hour(5) + 2s;
        rv->fills = {f1, f2};

        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(
            strategy::RunnerSlot{"btc", std::move(s0_own), {}, {}});
        slots.push_back(
            strategy::RunnerSlot{"eth", std::move(s1_own), {}, {}});

        strategy::RunnerOptions opts;
        opts.fail_on_hook_exception = true;
        strategy::Runner r(ds, rv, std::move(slots), opts,
                           [] { return Hour(5); });
        ASSERT_OK(r.Begin());
        EXPECT_FALSE(r.Drain());
        ASSERT_TRUE(r.HookError().has_value());
        EXPECT_EQ(r.HookError()->category, ErrorCategory::kInternal);
        EXPECT_TRUE(s1->fills_seen.empty());
        r.End();

        // Runner::Run() returns ErrorCategory::kInternal on hook throw.
        auto r_s0_own = std::make_unique<ProbeSlotStrategy>("s0", req0);
        auto* r_s0 = r_s0_own.get();
        r_s0->on_bar = [](strategy::Context&, const types::Symbol&, Timeframe,
                          const types::Bar&) {
            throw std::runtime_error("run loop boom");
        };
        std::vector<strategy::RunnerSlot> rslots;
        rslots.push_back(
            strategy::RunnerSlot{"btc", std::move(r_s0_own), {}, {}});
        strategy::RunnerOptions ropts;
        ropts.fail_on_hook_exception = true;
        ropts.fill_poll_interval = 0ms;
        ropts.fill_backstop_interval = 0ms;
        ropts.stale_quote_warning = 0ms;
        ropts.late_bar_error = 0ms;
        ropts.holdings_check_interval = 0ms;
        ropts.max_idle_sleep = 5ms;
        int turn = 0;
        ropts.on_loop_turn = [&] {
            if (++turn == 1) {
                ds->EmitBar("BTC/USD", Timeframe::kH1, BarAt(5));
            }
        };
        auto rv2 = std::make_shared<RecordingVenue>();
        strategy::Runner rr(ds, rv2, std::move(rslots), ropts,
                            [] { return Hour(5); });
        const auto run_res = rr.Run();
        ASSERT_FALSE(run_res.has_value());
        EXPECT_EQ(run_res.error().category, ErrorCategory::kInternal);
    }
}

TEST(RunnerTestMultiSlot,
     HoldingsCheckAcrossHealthyAndFaultedSlotsAndDefaultQuoteAsset) {
    using kestrel::testing::D;
    using namespace std::chrono_literals;

    // 1. RunnerOptions::default_quote_asset overrides bare equity quote asset
    // in ScopedVenue::GetBalances() reserved-cash overlay.
    {
        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->history = {BarAt(4)};
        auto rv = std::make_shared<RecordingVenue>();
        rv->balances = {types::Balance{"EUR", D("5000"), D("5000"), D("0")},
                        types::Balance{"USD", D("5000"), D("5000"), D("0")}};

        Requirements req_a;
        req_a.symbols = {"SAP"};
        req_a.bar_timeframes = {Timeframe::kH1};
        req_a.warmup_bars = 1;
        auto sa_own = std::make_unique<ProbeSlotStrategy>("sa", req_a);
        auto* sa = sa_own.get();
        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(
            strategy::RunnerSlot{"sap", std::move(sa_own), {}, {}});

        strategy::RunnerOptions opts;
        opts.default_quote_asset = "EUR";
        strategy::Runner r(ds, rv, std::move(slots), opts,
                           [] { return Hour(5); });
        ASSERT_OK(r.Begin());

        types::OrderRequest buy;
        buy.symbol = "SAP";
        buy.side = Side::kBuy;
        buy.type = OrderType::kLimit;
        buy.quantity = D("10");
        buy.limit_price = D("120");
        ASSERT_OK(sa->saved_ctx->Venue().PlaceOrder(buy));

        auto bals = sa->saved_ctx->Venue().GetBalances();
        ASSERT_OK(bals);
        ASSERT_EQ(bals->size(), 2u);
        EXPECT_EQ((*bals)[0].asset, "EUR");
        EXPECT_EQ((*bals)[0].available, D("3800"));
        EXPECT_EQ((*bals)[0].locked, D("1200"));
        EXPECT_EQ((*bals)[1].asset, "USD");
        EXPECT_EQ((*bals)[1].available, D("5000"));
        r.End();
    }

    // 2. CheckHoldings in Runner::Run() sums HeldPositions() on healthy slots
    // and falls back to mHoldingsStart + mNetBaseFills on faulted slots.
    {
        LogCapture captured;
        std::atomic<std::int64_t> sim_ms{
            std::chrono::duration_cast<std::chrono::milliseconds>(
                Hour(5).time_since_epoch())
                .count()};

        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->history = {BarAt(4)};
        auto rv = std::make_shared<RecordingVenue>();
        rv->pushes = true;
        rv->balances = {types::Balance{"BTC", D("5"), D("5"), D("0")},
                        types::Balance{"ETH", D("2"), D("2"), D("0")},
                        types::Balance{"USD", D("10000"), D("10000"), D("0")}};

        Requirements req0;
        req0.symbols = {"BTC/USD"};
        req0.bar_timeframes = {Timeframe::kH1};
        req0.warmup_bars = 1;
        Requirements req1 = req0;
        req1.symbols = {"ETH/USD"};

        auto s0_own = std::make_unique<ProbeSlotStrategy>("s0", req0);
        auto s1_own = std::make_unique<ProbeSlotStrategy>("s1", req1);
        auto* s0 = s0_own.get();
        auto* s1 = s1_own.get();

        // s0 adopts 3 of 5 BTC (2 unadopted), then throws on bar and stops
        // updating HeldPositions(); s1 adopts 2 ETH and stays healthy.
        s0->held_positions = std::map<types::Symbol, types::Decimal>{
            {"BTC/USD", D("3")}};
        s1->held_positions = std::map<types::Symbol, types::Decimal>{
            {"ETH/USD", D("2")}};
        s0->on_bar = [](strategy::Context&, const types::Symbol&, Timeframe,
                        const types::Bar&) {
            throw std::runtime_error("s0 fault");
        };

        std::vector<strategy::RunnerSlot> slots;
        slots.push_back(
            strategy::RunnerSlot{"btc_s", std::move(s0_own), {}, {}});
        slots.push_back(
            strategy::RunnerSlot{"eth_s", std::move(s1_own), {}, {}});

        strategy::RunnerOptions opts;
        opts.fill_poll_interval = 0ms;
        opts.fill_backstop_interval = 0ms;
        opts.stale_quote_warning = 0ms;
        opts.late_bar_error = 0ms;
        opts.holdings_check_interval = 10s;
        opts.max_idle_sleep = 1ms;

        std::unique_ptr<strategy::Runner> r;
        int turn = 0;
        opts.on_loop_turn = [&] {
            ++turn;
            if (turn == 1) {
                // Fault s0.
                ds->EmitBar("BTC/USD", Timeframe::kH1, BarAt(5));
            } else if (turn == 2) {
                // Resting stop sells 3 BTC on faulted s0 -> account BTC drops
                // from 5 to 2 (matching mHoldingsStart[5] + mNetBaseFills[-3]).
                types::Fill sell;
                sell.fill_id = "f-btc-close";
                sell.order_id = "ord-stop";
                sell.symbol = "BTC/USD";
                sell.side = Side::kSell;
                sell.quantity = D("3");
                sell.price = D("95");
                sell.time = types::FromEpochMillis(sim_ms.load());
                rv->fills = {sell};
                rv->balances = {
                    types::Balance{"BTC", D("2"), D("2"), D("0")},
                    types::Balance{"ETH", D("2"), D("2"), D("0")},
                    types::Balance{"USD", D("10285"), D("10285"), D("0")}};
                rv->Push(trading::ExecutionUpdate{.fill = sell});
            } else if (turn == 3) {
                sim_ms.fetch_add(15'000);  // Holdings check: 0 drift!
            } else if (turn == 4) {
                // External withdrawal steals 1 ETH -> s1 expects 2 ETH, account
                // has 1 ETH => holdings mismatch warning on ETH!
                rv->balances[1].total = D("1");
                rv->balances[1].available = D("1");
                sim_ms.fetch_add(15'000);
            } else {
                r->Stop();
            }
        };

        r = std::make_unique<strategy::Runner>(
            ds, rv, std::move(slots), opts,
            [&sim_ms] { return types::FromEpochMillis(sim_ms.load()); });
        ASSERT_OK(r->Run());
        EXPECT_FALSE(captured.Saw("holdings mismatch on BTC"));
        EXPECT_TRUE(captured.Saw("holdings mismatch on ETH"));
    }
}

namespace {

config::LoadOptions NoRunnerEnv(std::map<std::string, std::string> env = {}) {
    config::LoadOptions o;
    o.getenv = [env](const std::string& k) -> std::optional<std::string> {
        if (const auto it = env.find(k); it != env.end()) {
            return it->second;
        }
        return std::nullopt;
    };
    return o;
}

class ForwardingTestVenue final : public trading::TradingVenue {
   public:
    explicit ForwardingTestVenue(std::shared_ptr<trading::TradingVenue> inner)
        : mInner(std::move(inner)) {}

    std::string_view Name() const override { return mInner->Name(); }
    bool HasSharedAccountFills() const override {
        return mInner->HasSharedAccountFills();
    }
    std::string ClientOrderIdPrefix() const override {
        return mInner->ClientOrderIdPrefix();
    }
    bool OwnsClientOrderId(std::string_view id) const override {
        return mInner->OwnsClientOrderId(id);
    }
    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& req) override {
        return mInner->PlaceOrder(req);
    }
    types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& req) override {
        return mInner->PlaceOco(req);
    }
    types::Result<trading::CancelOutcome> CancelOrder(
        const std::string& id) override {
        return mInner->CancelOrder(id);
    }
    types::Result<std::vector<std::string>> CancelAll() override {
        return mInner->CancelAll();
    }
    types::Result<types::OrderStatus> GetOrder(
        const std::string& id) override {
        return mInner->GetOrder(id);
    }
    types::Result<types::OrderStatus> GetOrder(
        std::string_view sym, std::string_view id) override {
        return mInner->GetOrder(sym, id);
    }
    types::Result<std::vector<types::OrderStatus>> GetOpenOrders() override {
        return mInner->GetOpenOrders();
    }
    types::Result<std::vector<types::Fill>> GetFills(
        types::Timestamp since) override {
        return mInner->GetFills(since);
    }
    types::Result<std::vector<types::Fill>> GetFillsForSymbols(
        std::span<const types::Symbol> symbols, types::Timestamp since,
        const std::stop_token& stop = {}) override {
        return mInner->GetFillsForSymbols(symbols, since, stop);
    }
    types::Result<std::vector<types::Position>> GetPositions() override {
        return mInner->GetPositions();
    }
    types::Result<std::vector<types::Balance>> GetBalances() override {
        return mInner->GetBalances();
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
        trading::ExecutionCallback cb) override {
        return mInner->StreamExecutions(std::move(cb));
    }

   private:
    std::shared_ptr<trading::TradingVenue> mInner;
};

class ThreadSafeSlotVenue final : public trading::TradingVenue {
   public:
    mutable std::mutex mutex;
    std::vector<types::Balance> balances = {
        types::Balance{"USD", types::Decimal::FromInt(100000),
                       types::Decimal::FromInt(100000), types::Decimal()}};
    std::vector<types::Position> positions;
    std::vector<types::OrderStatus> open_orders;
    std::vector<types::Fill> fills;
    std::vector<types::OrderRequest> placed_orders;
    // The symbols of each GetFillsForSymbols call (the account fill sync).
    std::vector<std::vector<types::Symbol>> fills_for_symbols_calls;
    int next_id = 0;

    std::string_view Name() const override { return "fake_live"; }
    using trading::TradingVenue::GetOrder;

    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& req) override {
        std::lock_guard lock(mutex);
        const std::string id = "ord-" + std::to_string(++next_id);
        placed_orders.push_back(req);
        types::OrderStatus st;
        st.order_id = id;
        st.client_order_id = req.client_order_id;
        st.symbol = req.symbol;
        st.side = req.side;
        st.type = req.type;
        st.state = types::OrderState::kNew;
        st.quantity = req.quantity;
        st.limit_price = req.limit_price;
        st.stop_price = req.stop_price;
        open_orders.push_back(st);
        return types::OrderAcknowledgement{id, req.client_order_id, st.state,
                                           types::Now()};
    }

    types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& req) override {
        std::lock_guard lock(mutex);
        const std::string lim_id = "ord-" + std::to_string(++next_id);
        const std::string stp_id = "ord-" + std::to_string(++next_id);
        types::OrderStatus lim;
        lim.order_id = lim_id;
        lim.symbol = req.symbol;
        lim.side = req.side;
        lim.type = types::OrderType::kLimit;
        lim.state = types::OrderState::kNew;
        lim.quantity = req.quantity;
        lim.limit_price = req.limit_price;
        open_orders.push_back(lim);

        types::OrderStatus stp = lim;
        stp.order_id = stp_id;
        stp.type = types::OrderType::kStop;
        stp.limit_price.reset();
        stp.stop_price = req.stop_price;
        open_orders.push_back(stp);

        const auto now = types::Now();
        return types::OcoAcknowledgement{
            {lim_id, "", types::OrderState::kNew, now},
            {stp_id, "", types::OrderState::kNew, now}};
    }

    types::Result<trading::CancelOutcome> CancelOrder(
        const std::string& id) override {
        std::lock_guard lock(mutex);
        open_orders.erase(
            std::remove_if(open_orders.begin(), open_orders.end(),
                           [&](const types::OrderStatus& o) {
                               return o.order_id == id;
                           }),
            open_orders.end());
        return trading::CancelOutcome::kCancelled;
    }

    types::Result<std::vector<std::string>> CancelAll() override {
        std::lock_guard lock(mutex);
        std::vector<std::string> ids;
        for (const auto& o : open_orders) {
            ids.push_back(o.order_id);
        }
        open_orders.clear();
        return ids;
    }

    types::Result<types::OrderStatus> GetOrder(
        const std::string& id) override {
        std::lock_guard lock(mutex);
        for (const auto& o : open_orders) {
            if (o.order_id == id) {
                return o;
            }
        }
        return types::MakeError(ErrorCategory::kNotFound, "not open");
    }

    types::Result<std::vector<types::OrderStatus>> GetOpenOrders() override {
        std::lock_guard lock(mutex);
        return open_orders;
    }

    types::Result<std::vector<types::Fill>> GetFills(
        types::Timestamp since) override {
        std::lock_guard lock(mutex);
        std::vector<types::Fill> out;
        for (const auto& f : fills) {
            if (f.time >= since) {
                out.push_back(f);
            }
        }
        return out;
    }

    types::Result<std::vector<types::Fill>> GetFillsForSymbols(
        std::span<const types::Symbol> symbols, types::Timestamp since,
        const std::stop_token& /*stop*/ = {}) override {
        std::lock_guard lock(mutex);
        fills_for_symbols_calls.emplace_back(symbols.begin(), symbols.end());
        std::vector<types::Fill> out;
        for (const auto& f : fills) {
            if (f.time >= since && std::ranges::find(symbols, f.symbol) !=
                                       symbols.end()) {
                out.push_back(f);
            }
        }
        return out;
    }

    types::Result<std::vector<types::Position>> GetPositions() override {
        std::lock_guard lock(mutex);
        return positions;
    }

    types::Result<std::vector<types::Balance>> GetBalances() override {
        std::lock_guard lock(mutex);
        return balances;
    }
};

class ThreadSafeStateStore final : public strategy::StateStore {
   public:
    mutable std::mutex mutex;
    std::map<std::string, std::string> kv;
    std::vector<std::string> loaded_keys;
    std::vector<std::string> saved_keys;
    std::string throw_on_save_key;

    types::Result<std::optional<std::string>> Load(
        const std::string& key) override {
        std::lock_guard lock(mutex);
        loaded_keys.push_back(key);
        const auto it = kv.find(key);
        if (it == kv.end()) {
            return std::optional<std::string>{std::nullopt};
        }
        return std::optional<std::string>{it->second};
    }

    types::Result<void> Save(const std::string& key,
                             const std::string& value) override {
        std::lock_guard lock(mutex);
        if (!throw_on_save_key.empty() && key == throw_on_save_key) {
            throw std::runtime_error("simulated StateStore::Save failure");
        }
        saved_keys.push_back(key);
        kv[key] = value;
        return {};
    }

    types::Result<void> Erase(const std::string& key) override {
        std::lock_guard lock(mutex);
        kv.erase(key);
        return {};
    }
};

types::Bar MakeRecentBar(types::Timestamp open_time, const char* o,
                         const char* h, const char* l, const char* c) {
    using kestrel::testing::D;
    types::Bar b;
    b.open_time = open_time;
    b.open = D(o);
    b.high = D(h);
    b.low = D(l);
    b.close = D(c);
    b.volume = D("100");
    return b;
}

}  // namespace

// End-to-end cross-venue parity for real `Breakout` slots (`risk_fraction` +
// `allocation`) built through `CreateRunner(cfg, ...)`: when Slot 1 has a
// resting kStop buy, Slot 2 sizes identically against a non-locking live venue
// (available == total) and PaperTradingVenue (available == total - locked),
// neither over-committing shared cash nor double-subtracting locked cash.
TEST(RunnerTestMultiSlot,
     BreakoutAllocatedSlotsMatchReservedCashAcrossLiveAndPaperVenues) {
    using kestrel::testing::D;

    const char* toml = R"(
[general]
provider = "binanceus"
mode = "paper"

[paper]
initial_balances = { USD = "12000" }
maker_fee_bps = 0
taker_fee_bps = 0
slippage_bps = 0

[[strategies]]
label = "btc_bo"
strategy = "breakout"
symbol = "BTC/USD"
timeframe = "1h"
setup = "inside"
stop_buffer_bps = "0"
target_multiple = "0"
risk_fraction = "0.1"
allocation = "10000"
quantity = "1000"

[[strategies]]
label = "eth_bo"
strategy = "breakout"
symbol = "ETH/USD"
timeframe = "1h"
setup = "inside"
stop_buffer_bps = "0"
target_multiple = "0"
risk_fraction = "0.1"
allocation = "10000"
quantity = "1000"
)";
    auto cfg = config::BinanceUSConfiguration::Parse(toml, NoRunnerEnv());
    ASSERT_OK(cfg);

    const auto base_hour = types::FromEpochSeconds(
        (types::ToEpochSeconds(types::Now()) / 3600 - 24) * 3600);
    const auto rh = [&](int h) { return base_hour + std::chrono::hours(h); };

    const auto run_scenario =
        [&](bool use_paper_venue) -> std::pair<types::Decimal, types::Decimal> {
        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->bars_by_symbol[{"BTC/USD", Timeframe::kH1}] = {
            MakeRecentBar(rh(1), "95", "110", "80", "98")};
        ds->bars_by_symbol[{"ETH/USD", Timeframe::kH1}] = {
            MakeRecentBar(rh(1), "95", "110", "80", "98")};

        std::shared_ptr<ThreadSafeSlotVenue> fv;
        std::shared_ptr<trading::PaperTradingVenue> pv;
        if (use_paper_venue) {
            pv = std::make_shared<trading::PaperTradingVenue>(
                ds, cfg->GetPaperOptions(), types::Now);
        } else {
            fv = std::make_shared<ThreadSafeSlotVenue>();
            fv->balances = {
                types::Balance{"USD", D("12000"), D("12000"), D("0")}};
        }

        auto runner = CreateRunner(
            *cfg,
            [&](const config::Configuration&) -> types::Result<Components> {
                std::shared_ptr<trading::TradingVenue> shared =
                    use_paper_venue
                        ? std::static_pointer_cast<trading::TradingVenue>(pv)
                        : std::static_pointer_cast<trading::TradingVenue>(fv);
                return Components{
                    ds, std::make_unique<ForwardingTestVenue>(shared)};
            });
        EXPECT_TRUE(runner.has_value());
        if (!runner) {
            return {};
        }
        const auto begun = (*runner)->Begin();
        EXPECT_TRUE(begun.has_value());
        if (!begun) {
            return {};
        }

        if (use_paper_venue) {
            for (const char* sym : {"BTC/USD", "ETH/USD"}) {
                types::Quote q;
                q.symbol = sym;
                q.bid = D("98");
                q.ask = D("98");
                q.last = D("98");
                q.received_time = types::Now();
                pv->OnQuote(q);
                if (ds->quote_callback) {
                    ds->quote_callback(q);
                }
            }
            (*runner)->Drain();
        }

        // 1. Inside bar on BTC/USD (trigger = 99.99 + tick 0.01 = 100.00) ->
        // resting kStop buy of 99 BTC @ $100 ($9,900 reserved).
        ds->EmitBar("BTC/USD", Timeframe::kH1,
                    MakeRecentBar(rh(2), "97", "99.99", "96", "98"));
        (*runner)->Drain();

        // 2. Inside bar on ETH/USD while BTC/USD's kStop buy is still resting
        // -> $2,100 effective cash remaining -> 20.79 ETH @ $100.
        ds->EmitBar("ETH/USD", Timeframe::kH1,
                    MakeRecentBar(rh(2), "97", "99.99", "96", "98"));
        (*runner)->Drain();

        types::Decimal btc_qty;
        types::Decimal eth_qty;
        const auto open =
            use_paper_venue ? pv->GetOpenOrders() : fv->GetOpenOrders();
        if (open) {
            for (const auto& o : *open) {
                if (o.symbol == "BTC/USD" && o.side == types::Side::kBuy) {
                    btc_qty = o.quantity;
                } else if (o.symbol == "ETH/USD" &&
                           o.side == types::Side::kBuy) {
                    eth_qty = o.quantity;
                }
            }
        }
        (*runner)->End();
        return {btc_qty, eth_qty};
    };

    const auto [live_btc, live_eth] = run_scenario(/*use_paper_venue=*/false);
    const auto [paper_btc, paper_eth] = run_scenario(/*use_paper_venue=*/true);
    EXPECT_EQ(live_btc, D("99"));
    EXPECT_EQ(paper_btc, D("99"));
    EXPECT_EQ(live_eth, D("20.79"));
    EXPECT_EQ(paper_eth, D("20.79"));
}

// End-to-end `CreateRunner(cfg, ...)` verification of:
//  1) `slot/<label>/` vs legacy unprefixed StateStore keys on Begin(),
//  2) 0 subscriptions for untraded `[general] symbols \ U`,
//  3) TOML `[risk]` + `[risk.<label>]` wiring into `runner->RiskGate()` for
//     per-symbol overrides and per-slot stateful counters/streak isolation, and
//  4) threaded `Runner::Run()` runtime per-slot fault isolation on real
//     `mean_reversion` slots.
// The starting cost basis syncs account_fills for every [general] symbol,
// including one no slot trades, through the runner's own wrappers (the
// order tracker, the risk gate and the live-venue timing wrapper): each must
// pass GetFillsForSymbols on, or the sync would fall back to the slots'
// symbols and mark the others synced without fetching them.
TEST(RunnerTestMultiSlot,
     StartingBasisSyncReachesTheLiveVenueForEveryGeneralSymbol) {
    using kestrel::testing::D;
    using namespace std::chrono_literals;

    auto cfg = config::BinanceUSConfiguration::Parse(
        R"(
[general]
provider = "binanceus"
mode = "live"
symbols = ["BTC/USD", "ETH/USD", "SOL/USD", "DOGE/USD"]

[database]
host = "db.local"

[risk]
max_open_orders = 5

[[strategies]]
label = "btc_ma"
strategy = "ma_crossover"
symbol = "BTC/USD"
timeframe = "1h"
quantity = "0.01"

[[strategies]]
label = "te"
strategy = "trend_ensemble"
symbols = ["ETH/USD", "SOL/USD"]
allocation = "5000"
adopt_holdings = true
)",
        NoRunnerEnv({{"KESTREL_BINANCEUS_API_KEY", "k"},
                     {"KESTREL_BINANCEUS_API_SECRET", "s"}}));
    ASSERT_OK(cfg);

    auto ds = std::make_shared<MultiSlotDataSource>();
    auto fv = std::make_shared<ThreadSafeSlotVenue>();
    // A fill on DOGE/USD, which [general] lists but no slot trades.
    types::Fill doge;
    doge.fill_id = "doge-1";
    doge.order_id = "manual-1";
    doge.symbol = "DOGE/USD";
    doge.side = types::Side::kBuy;
    doge.price = D("0.1");
    doge.quantity = D("100");
    doge.fee_asset = "USD";
    doge.time = types::Now() - 1h;
    fv->fills.push_back(doge);

    int loader_calls = 0;
    std::vector<types::Fill> loaded;
    auto runner = CreateRunner(
        *cfg,
        [&](const config::Configuration&) -> types::Result<Components> {
            return Components{ds, std::make_unique<ForwardingTestVenue>(fv)};
        },
        OpenTradeLog, OpenStateStore,
        // As OpenAccountFills's loader does (db::SyncAccountFills), without
        // the database: ask the venue it is handed for [general] symbols.
        [&](const config::Configuration& c, const std::string&) {
            return types::Result<strategy::RunnerOptions::StartingFillsLoader>(
                [&, symbols = c.GetSymbols()](
                    trading::TradingVenue& venue,
                    const strategy::RunnerOptions::Clock& clock)
                    -> types::Result<types::StartingFills> {
                    ++loader_calls;
                    auto fills =
                        venue.GetFillsForSymbols(symbols, clock() - 24h);
                    if (!fills) {
                        return std::unexpected(fills.error());
                    }
                    loaded = *fills;
                    return types::StartingFills{clock(), std::move(*fills)};
                });
        });
    ASSERT_OK(runner);
    ASSERT_NE((*runner)->RiskGate(), nullptr);
    ASSERT_OK((*runner)->Begin());

    EXPECT_EQ(loader_calls, 1);
    {
        std::lock_guard lock(fv->mutex);
        ASSERT_EQ(fv->fills_for_symbols_calls.size(), 1u);
        EXPECT_EQ(fv->fills_for_symbols_calls[0],
                  (std::vector<types::Symbol>{"BTC/USD", "ETH/USD", "SOL/USD",
                                              "DOGE/USD"}));
    }
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded[0].fill_id, "doge-1");

    (*runner)->End();
}

TEST(RunnerTestMultiSlot,
     CreateRunnerEndToEndStateKeysSubscriptionsRiskWiringAndThreadedRunFaults) {
    using kestrel::testing::D;
    using namespace std::chrono_literals;

    const auto base_hour = types::FromEpochSeconds(
        (types::ToEpochSeconds(types::Now()) / 3600 - 24) * 3600);
    const auto rh = [&](int h) { return base_hour + std::chrono::hours(h); };

    // 1 & 2. StateStore `slot/<label>/` keys (vs legacy unprefixed) + active
    // union U subscription filtering (DOGE/USD in GetSymbols() \ U excluded).
    {
        auto multi_cfg = config::BinanceUSConfiguration::Parse(
            R"(
[general]
provider = "binanceus"
mode = "paper"
symbols = ["BTC/USD", "ETH/USD", "SOL/USD", "DOGE/USD"]

[database]
dbname = "offline_fake"

[[strategies]]
label = "btc_mr"
strategy = "mean_reversion"
symbol = "BTC/USD"
timeframe = "1h"
quantity = "1"

[[strategies]]
label = "eth_mr"
strategy = "mean_reversion"
symbol = "ETH/USD"
timeframe = "1h"
quantity = "2"

[[strategies]]
label = "sol_ma"
strategy = "ma_crossover"
symbol = "SOL/USD"
timeframe = "1h"
quantity = "5"
)",
            NoRunnerEnv());
        ASSERT_OK(multi_cfg);

        auto ds = std::make_shared<MultiSlotDataSource>();
        auto fv = std::make_shared<ThreadSafeSlotVenue>();
        auto state = std::make_shared<ThreadSafeStateStore>();
        int state_opens = 0;

        auto runner = CreateRunner(
            *multi_cfg,
            [&](const config::Configuration&) -> types::Result<Components> {
                return Components{ds,
                                  std::make_unique<ForwardingTestVenue>(fv)};
            },
            OpenTradeLog,
            [&](const config::Configuration&, const std::string&)
                -> types::Result<std::shared_ptr<strategy::StateStore>> {
                ++state_opens;
                return std::shared_ptr<strategy::StateStore>(state);
            });
        ASSERT_OK(runner);
        ASSERT_OK((*runner)->Begin());

        auto count_sub = [&](std::string_view sym) {
            int n = 0;
            for (const auto& sub : ds->bar_subs) {
                if (std::ranges::find(sub.symbols, sym) != sub.symbols.end()) {
                    ++n;
                }
            }
            return n;
        };
        EXPECT_EQ(count_sub("BTC/USD"), 1);
        EXPECT_EQ(count_sub("ETH/USD"), 1);
        EXPECT_EQ(count_sub("SOL/USD"), 1);
        EXPECT_EQ(count_sub("DOGE/USD"), 0);

        (*runner)->End();
        EXPECT_EQ(state_opens, 1);
        EXPECT_NE(std::ranges::find(state->loaded_keys,
                                    "slot/btc_mr/mean_reversion/BTC/USD"),
                  state->loaded_keys.end());
        EXPECT_NE(std::ranges::find(state->loaded_keys,
                                    "slot/eth_mr/mean_reversion/ETH/USD"),
                  state->loaded_keys.end());

        auto legacy_cfg = config::BinanceUSConfiguration::Parse(
            R"(
[general]
provider = "binanceus"
mode = "paper"
symbols = ["BTC/USD"]

[database]
dbname = "offline_fake"

[strategy]
symbol = "BTC/USD"
timeframe = "1h"
quantity = "1"
)",
            NoRunnerEnv());
        ASSERT_OK(legacy_cfg);
        auto legacy_ds = std::make_shared<MultiSlotDataSource>();
        auto legacy_fv = std::make_shared<ThreadSafeSlotVenue>();
        auto legacy_state = std::make_shared<ThreadSafeStateStore>();
        auto legacy_runner = CreateRunner(
            "mean_reversion", *legacy_cfg,
            [&](const config::Configuration&) -> types::Result<Components> {
                return Components{
                    legacy_ds,
                    std::make_unique<ForwardingTestVenue>(legacy_fv)};
            },
            OpenTradeLog,
            [&](const config::Configuration&, const std::string&)
                -> types::Result<std::shared_ptr<strategy::StateStore>> {
                return std::shared_ptr<strategy::StateStore>(legacy_state);
            });
        ASSERT_OK(legacy_runner);
        ASSERT_OK((*legacy_runner)->Begin());
        (*legacy_runner)->End();
        EXPECT_NE(std::ranges::find(legacy_state->loaded_keys,
                                    "mean_reversion/BTC/USD"),
                  legacy_state->loaded_keys.end());
    }

    // 3. TOML `[risk]` + `[risk.<label>]` -> `CreateRunner` -> `RiskGate()`
    // end-to-end per-symbol overrides and per-slot stateful counters.
    {
        auto risk_cfg = config::BinanceUSConfiguration::Parse(
            R"(
[general]
provider = "binanceus"
mode = "paper"

[risk]
max_total_notional = "15500"
max_order_notional = "3000"
max_position_notional = "6000"
max_open_orders = 4
max_orders_per_minute = 5

[risk.btc_mr]
max_order_notional = "5000"
max_position_notional = "10000"
max_consecutive_losses = 2

[risk.trend]
max_order_notional = "1500"
allowed_symbols = ["SOL/USD"]
max_open_orders = 2
max_orders_per_minute = 2

[[strategies]]
label = "btc_mr"
strategy = "mean_reversion"
symbol = "BTC/USD"
timeframe = "1h"
quantity = "1"

[[strategies]]
label = "eth_mr"
strategy = "mean_reversion"
symbol = "ETH/USD"
timeframe = "1h"
quantity = "1"

[[strategies]]
label = "trend"
strategy = "trend_ensemble"
symbols = ["SOL/USD", "ADA/USD"]
timeframe = "1d"
allocation = "5000"
)",
            NoRunnerEnv());
        ASSERT_OK(risk_cfg);

        const auto limit_order = [](const char* sym, types::Side side,
                                    const char* qty, const char* px) {
            types::OrderRequest r;
            r.symbol = sym;
            r.side = side;
            r.type = types::OrderType::kLimit;
            r.quantity = D(qty);
            r.limit_price = D(px);
            return r;
        };

        auto ds = std::make_shared<MultiSlotDataSource>();
        auto fv = std::make_shared<ThreadSafeSlotVenue>();
        auto runner = CreateRunner(
            *risk_cfg,
            [&](const config::Configuration&) -> types::Result<Components> {
                return Components{ds,
                                  std::make_unique<ForwardingTestVenue>(fv)};
            });
        ASSERT_OK(runner);
        ASSERT_OK((*runner)->Begin());
        auto gate = (*runner)->RiskGate();
        ASSERT_NE(gate, nullptr);

        const auto t0 = types::Now();
        gate->ResetDailyBaseline({}, t0);
        for (const char* s : {"BTC/USD", "ETH/USD", "SOL/USD", "ADA/USD"}) {
            gate->NoteReferencePrice(s, D("100"));
        }

        // 3a. Per-symbol allowed_symbols & max_order_notional overrides, plus
        // per-slot 2/2 open & rate quotas on `trend` without exhausting the
        // global 5/min limit.
        const auto buy = [&](const char* sym, const char* qty) {
            return limit_order(sym, types::Side::kBuy, qty, "100");
        };
        EXPECT_FALSE(gate->PlaceOrder(buy("ADA/USD", "5")).has_value());
        EXPECT_FALSE(gate->PlaceOrder(buy("SOL/USD", "20")).has_value());
        ASSERT_OK(gate->PlaceOrder(buy("SOL/USD", "10")));
        ASSERT_OK(gate->PlaceOrder(buy("SOL/USD", "15")));
        EXPECT_FALSE(gate->PlaceOrder(buy("SOL/USD", "1")).has_value());

        // Clear open orders and verify `trend`'s 2/min rate limit still blocks
        // a 3rd SOL/USD order independently of `max_open_orders = 2`.
        fv->open_orders.clear();
        EXPECT_FALSE(gate->PlaceOrder(buy("SOL/USD", "1")).has_value());

        // Global minute quota is still 2/5 (3 left): BTC/USD relaxed 4500
        // order passes, ETH/USD 3500 fails (> inherited 3000), ETH/USD 3000
        // passes, and ETH/USD places the 5th order before global 5/5 blocks.
        ASSERT_OK(gate->PlaceOrder(buy("BTC/USD", "45")));
        EXPECT_FALSE(gate->PlaceOrder(buy("ETH/USD", "35")).has_value());
        ASSERT_OK(gate->PlaceOrder(buy("ETH/USD", "30")));
        fv->open_orders.clear();
        ASSERT_OK(gate->PlaceOrder(buy("ETH/USD", "1")));
        EXPECT_FALSE(gate->PlaceOrder(buy("ETH/USD", "1")).has_value());
        (*runner)->End();

        // 3b. Per-slot `max_consecutive_losses` in a fresh runner with clear
        // order-rate and open-order quotas (and both SOL/USD + ADA/USD allowed
        // on `trend`), proving that:
        //   - losses aggregate across `trend`'s symbols (SOL/USD + ADA/USD),
        //   - an intervening WIN on sibling `btc_mr` (BTC/USD) does NOT reset
        //     `trend`'s streak,
        //   - tripping `trend`'s streak blocks new entries on SOL/USD & ADA/USD
        //     (with a consecutive-loss rejection) while allowing reducing exits
        //     on SOL/USD and new entries on BTC/USD & ETH/USD, and
        //   - a winning close on ADA/USD resets `trend`'s streak so SOL/USD can
        //     enter immediately within the same minute.
        auto streak_cfg = config::BinanceUSConfiguration::Parse(
            R"(
[general]
provider = "binanceus"
mode = "paper"

[risk]
max_open_orders = 6
max_orders_per_minute = 10

[risk.btc_mr]
max_consecutive_losses = 2

[risk.trend]
max_open_orders = 4
max_orders_per_minute = 4
max_consecutive_losses = 2

[[strategies]]
label = "btc_mr"
strategy = "mean_reversion"
symbol = "BTC/USD"
timeframe = "1h"
quantity = "1"

[[strategies]]
label = "eth_mr"
strategy = "mean_reversion"
symbol = "ETH/USD"
timeframe = "1h"
quantity = "1"

[[strategies]]
label = "trend"
strategy = "trend_ensemble"
symbols = ["SOL/USD", "ADA/USD"]
timeframe = "1d"
allocation = "5000"
)",
            NoRunnerEnv());
        ASSERT_OK(streak_cfg);

        auto ds2 = std::make_shared<MultiSlotDataSource>();
        auto fv2 = std::make_shared<ThreadSafeSlotVenue>();
        auto runner2 = CreateRunner(
            *streak_cfg,
            [&](const config::Configuration&) -> types::Result<Components> {
                return Components{ds2,
                                  std::make_unique<ForwardingTestVenue>(fv2)};
            });
        ASSERT_OK(runner2);
        ASSERT_OK((*runner2)->Begin());
        auto gate2 = (*runner2)->RiskGate();
        ASSERT_NE(gate2, nullptr);

        const auto start = types::Now();
        fv2->positions = {
            types::Position{"SOL/USD", D("3"), D("100"), types::Decimal()},
            types::Position{"ADA/USD", D("3"), D("100"), types::Decimal()},
            types::Position{"BTC/USD", D("3"), D("100"), types::Decimal()}};
        gate2->ResetDailyBaseline(fv2->positions, start);
        for (const char* s : {"BTC/USD", "ETH/USD", "SOL/USD", "ADA/USD"}) {
            gate2->NoteReferencePrice(s, D("100"));
        }

        const auto push_fill = [&](const char* id, const char* sym,
                                   const char* px, int ms) {
            types::Fill f;
            f.fill_id = id;
            f.symbol = sym;
            f.side = types::Side::kSell;
            f.quantity = D("1");
            f.price = D(px);
            f.fee_asset = "USD";
            f.time = start + std::chrono::milliseconds(ms);
            fv2->fills.push_back(f);
        };

        // 1 loss on SOL/USD + 1 WIN on sibling BTC/USD: streak on `trend` is 1
        // (< 2), so `trend` is NOT tripped yet (sanity check that rate/open
        // limits are completely clear). Then 2nd loss on ADA/USD brings `trend`
        // to 2 consecutive losses (proving BTC/USD's win did not reset it!).
        push_fill("f1", "SOL/USD", "90", 10);
        push_fill("f2", "BTC/USD", "125", 20);
        ASSERT_OK(gate2->PlaceOrder(
            limit_order("SOL/USD", types::Side::kBuy, "1", "100")));
        fv2->open_orders.clear();

        push_fill("f3", "ADA/USD", "85", 30);

        const auto sol_blocked = gate2->PlaceOrder(
            limit_order("SOL/USD", types::Side::kBuy, "1", "100"));
        ASSERT_FALSE(sol_blocked.has_value());
        EXPECT_NE(sol_blocked.error().message.find("consecutive"),
                  std::string::npos)
            << sol_blocked.error().message;
        const auto ada_blocked = gate2->PlaceOrder(
            limit_order("ADA/USD", types::Side::kBuy, "1", "100"));
        ASSERT_FALSE(ada_blocked.has_value());
        EXPECT_NE(ada_blocked.error().message.find("consecutive"),
                  std::string::npos)
            << ada_blocked.error().message;

        // Position-reducing sell on `trend` and new buys on sibling slots pass.
        ASSERT_OK(gate2->PlaceOrder(
            limit_order("SOL/USD", types::Side::kSell, "1", "100")));
        ASSERT_OK(gate2->PlaceOrder(
            limit_order("BTC/USD", types::Side::kBuy, "1", "100")));
        ASSERT_OK(gate2->PlaceOrder(
            limit_order("ETH/USD", types::Side::kBuy, "1", "100")));
        fv2->open_orders.clear();

        // Winning close inside `trend` (ADA/USD) resets `trend`'s loss streak,
        // allowing SOL/USD to buy again within the same minute (3/4 minute
        // quota used on `trend`).
        push_fill("f4", "ADA/USD", "130", 40);
        ASSERT_OK(gate2->PlaceOrder(
            limit_order("SOL/USD", types::Side::kBuy, "1", "100")));
        (*runner2)->End();
    }

    // 4. Threaded `Runner::Run()` runtime per-slot fault isolation on real
    // `mean_reversion` slots built via `CreateRunner`.
    {
        auto fault_cfg = config::BinanceUSConfiguration::Parse(
            R"(
[general]
provider = "binanceus"
mode = "paper"

[database]
dbname = "offline_fake"

[risk]
max_order_notional = "50000"

[[strategies]]
label = "btc_mr"
strategy = "mean_reversion"
symbol = "BTC/USD"
timeframe = "1h"
rsi_period = 2
oversold = 40
overbought = 90
atr_stop = "2"
atr_bars = 2
quantity = "1"

[[strategies]]
label = "eth_mr"
strategy = "mean_reversion"
symbol = "ETH/USD"
timeframe = "1h"
rsi_period = 2
oversold = 40
overbought = 90
quantity = "1"
)",
            NoRunnerEnv());
        ASSERT_OK(fault_cfg);

        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->history = {
            MakeRecentBar(rh(1), "100", "102", "98", "100"),
            MakeRecentBar(rh(2), "100", "102", "98", "101"),
            MakeRecentBar(rh(3), "101", "103", "99", "100"),
        };
        auto fv = std::make_shared<ThreadSafeSlotVenue>();
        fv->positions = {
            types::Position{"BTC/USD", D("1"), D("100"), types::Decimal()}};
        auto state = std::make_shared<ThreadSafeStateStore>();
        state->kv["slot/btc_mr/mean_reversion/BTC/USD"] =
            R"({"held":"1","entry_price":"100","entry_atr":"4",)"
            R"("stop_price":"92","bars_held":1})";

        auto runner = CreateRunner(
            *fault_cfg,
            [&](const config::Configuration&) -> types::Result<Components> {
                return Components{ds,
                                  std::make_unique<ForwardingTestVenue>(fv)};
            },
            OpenTradeLog,
            [&](const config::Configuration&, const std::string&)
                -> types::Result<std::shared_ptr<strategy::StateStore>> {
                return std::shared_ptr<strategy::StateStore>(state);
            });
        ASSERT_OK(runner);

        std::promise<void> started;
        std::once_flag once;
        (*runner)->SetLoopCallback(
            [&] { std::call_once(once, [&] { started.set_value(); }); }, 2ms);

        types::Result<void> run_res;
        std::thread loop_thread([&] { run_res = (*runner)->Run(); });
        struct LoopThreadGuard {
            strategy::Runner* r;
            std::thread& t;
            ~LoopThreadGuard() {
                if (t.joinable()) {
                    r->Stop();
                    t.join();
                }
            }
        } loop_guard{runner->get(), loop_thread};

        if (started.get_future().wait_for(5s) != std::future_status::ready) {
            FAIL() << "Runner::Run() failed to enter event loop within 5s";
        }

        auto gate = (*runner)->RiskGate();
        if (!gate) {
            FAIL() << "Expected non-null RiskGate() once Runner::Run() began";
        }

        {
            std::lock_guard lock(fv->mutex);
            types::OrderStatus btc_entry;
            btc_entry.order_id = "entry-btc";
            btc_entry.symbol = "BTC/USD";
            btc_entry.side = types::Side::kBuy;
            btc_entry.type = types::OrderType::kLimit;
            btc_entry.state = types::OrderState::kNew;
            btc_entry.quantity = D("1");
            btc_entry.limit_price = D("95");
            fv->open_orders.push_back(btc_entry);

            types::OrderStatus eth_entry = btc_entry;
            eth_entry.order_id = "entry-eth";
            eth_entry.symbol = "ETH/USD";
            fv->open_orders.push_back(eth_entry);
        }
        {
            std::lock_guard lock(state->mutex);
            state->throw_on_save_key = "slot/btc_mr/mean_reversion/BTC/USD";
        }

        // Emit runtime bar on BTC/USD -> `btc_mr` throws in `StateStore::Save`.
        ds->EmitBar("BTC/USD", Timeframe::kH1,
                    MakeRecentBar(rh(4), "100", "102", "99", "101"));

        const auto entry_open = [&] {
            std::lock_guard lock(fv->mutex);
            return std::ranges::any_of(fv->open_orders, [](const auto& o) {
                return o.order_id == "entry-btc";
            });
        };
        const auto halt_deadline = std::chrono::steady_clock::now() + 5s;
        while ((!gate->IsSymbolHalted("BTC/USD") || entry_open()) &&
               std::chrono::steady_clock::now() < halt_deadline) {
            std::this_thread::sleep_for(2ms);
        }
        EXPECT_TRUE(gate->IsSymbolHalted("BTC/USD"));
        EXPECT_FALSE(gate->IsSymbolHalted("ETH/USD"));
        EXPECT_FALSE(gate->IsHalted());

        {
            std::lock_guard lock(fv->mutex);
            bool saw_btc_entry = false;
            bool saw_btc_stop = false;
            bool saw_eth_entry = false;
            for (const auto& o : fv->open_orders) {
                if (o.order_id == "entry-btc") {
                    saw_btc_entry = true;
                }
                if (o.symbol == "BTC/USD" &&
                    o.type == types::OrderType::kStop &&
                    o.side == types::Side::kSell) {
                    saw_btc_stop = true;
                }
                if (o.order_id == "entry-eth") {
                    saw_eth_entry = true;
                }
            }
            EXPECT_FALSE(saw_btc_entry);
            EXPECT_TRUE(saw_btc_stop);
            EXPECT_TRUE(saw_eth_entry);
            fv->open_orders.erase(
                std::remove_if(fv->open_orders.begin(), fv->open_orders.end(),
                               [](const auto& o) {
                                   return o.order_id == "entry-eth";
                               }),
                fv->open_orders.end());
        }

        const std::size_t btc_saves_before = [&] {
            std::lock_guard lock(state->mutex);
            state->throw_on_save_key.clear();
            return static_cast<std::size_t>(std::ranges::count_if(
                state->saved_keys, [](const std::string& k) {
                    return k.starts_with("slot/btc_mr/");
                }));
        }();
        const std::size_t orders_before = [&] {
            std::lock_guard lock(fv->mutex);
            return fv->placed_orders.size();
        }();

        // Emit subsequent BTC/USD bar then oversold ETH/USD bar: disabled
        // `btc_mr` does nothing while `eth_mr` buys ETH/USD!
        ds->EmitBar("BTC/USD", Timeframe::kH1,
                    MakeRecentBar(rh(5), "101", "103", "98", "100"));
        ds->EmitBar("ETH/USD", Timeframe::kH1,
                    MakeRecentBar(rh(5), "100", "100", "75", "80"));

        const auto eth_deadline = std::chrono::steady_clock::now() + 5s;
        bool eth_traded = false;
        while (std::chrono::steady_clock::now() < eth_deadline) {
            {
                std::lock_guard lock(fv->mutex);
                for (std::size_t i = orders_before;
                     i < fv->placed_orders.size(); ++i) {
                    if (fv->placed_orders[i].symbol == "ETH/USD" &&
                        fv->placed_orders[i].side == types::Side::kBuy) {
                        eth_traded = true;
                    }
                }
            }
            if (eth_traded) {
                break;
            }
            std::this_thread::sleep_for(2ms);
        }
        EXPECT_TRUE(eth_traded);

        (*runner)->Stop();
        loop_thread.join();
        ASSERT_OK(run_res);

        {
            std::lock_guard lock(fv->mutex);
            for (std::size_t i = orders_before;
                 i < fv->placed_orders.size(); ++i) {
                EXPECT_NE(fv->placed_orders[i].symbol, "BTC/USD");
            }
        }
        {
            std::lock_guard lock(state->mutex);
            const auto btc_saves_after =
                static_cast<std::size_t>(std::ranges::count_if(
                    state->saved_keys, [](const std::string& k) {
                        return k.starts_with("slot/btc_mr/");
                    }));
            EXPECT_EQ(btc_saves_after, btc_saves_before);
        }
    }
}

TEST(RunnerTestMultiSlot,
     QueuedBuyFillsAreNotDoubleDeductedAcrossPushesOcosAndShorts) {
    using kestrel::testing::D;
    const auto t0 = Hour(100);

    const auto usd_available = [](trading::TradingVenue& v) {
        auto bals = v.GetBalances();
        EXPECT_TRUE(bals.has_value());
        if (!bals) {
            return types::Decimal();
        }
        for (const auto& b : *bals) {
            if (b.asset == "USD") {
                return b.available;
            }
        }
        return types::Decimal();
    };

    // 1. Pushed buy fill on Slot 2 queued behind Slot 1's sell fill on
    // PaperTradingVenue (#86): Slot 1 sees exact post-fill available cash
    // (500 USD, not 0 from double-deducting Slot 2's 700 USD buy), while Slot
    // 2's SpotBook keeps Equity = 800 and FreeCash = 100 via VenueFilled.
    {
        types::Timestamp now = t0;
        auto ds = std::make_shared<MultiSlotDataSource>();
        for (const char* sym : {"A/USD", "B/USD", "C/USD"}) {
            ds->bars_by_symbol[{sym, Timeframe::kD1}] = {
                MakeRecentBar(t0 - std::chrono::hours(24), "100", "100", "100",
                              "100")};
        }
        trading::PaperOptions paper_opts;
        paper_opts.initial_balances = {{"USD", D("1000")}, {"A", D("2")}};
        paper_opts.maker_fee_rate = D("0");
        paper_opts.taker_fee_rate = D("0");
        paper_opts.slippage = D("0");
        auto pv = std::make_shared<trading::PaperTradingVenue>(
            ds, paper_opts, [&] { return now; });

        struct CoreSlot final : strategy::Strategy {
            types::Decimal avail_on_sell_fill;
            bool c_buy_placed = false;
            std::string_view Name() const override { return "core"; }
            Requirements Needs() const override {
                Requirements r;
                r.symbols = {"A/USD", "C/USD"};
                r.bar_timeframes = {Timeframe::kD1};
                r.warmup_bars = 2;
                return r;
            }
            void OnBar(strategy::Context& ctx, const types::Symbol& sym,
                       Timeframe, const types::Bar&) override {
                if (sym == "A/USD") {
                    types::OrderRequest sell;
                    sell.symbol = "A/USD";
                    sell.side = types::Side::kSell;
                    sell.type = types::OrderType::kMarket;
                    sell.quantity = D("2");
                    EXPECT_TRUE(ctx.Venue().PlaceOrder(sell).has_value());
                }
            }
            void OnFill(strategy::Context& ctx,
                        const types::Fill& fill) override {
                if (fill.symbol == "A/USD" &&
                    fill.side == types::Side::kSell) {
                    auto bals = ctx.Venue().GetBalances();
                    ASSERT_TRUE(bals.has_value());
                    for (const auto& b : *bals) {
                        if (b.asset == "USD") {
                            avail_on_sell_fill = b.available;
                        }
                    }
                    types::OrderRequest buy;
                    buy.symbol = "C/USD";
                    buy.side = types::Side::kBuy;
                    buy.type = types::OrderType::kMarket;
                    buy.quantity = D("3");
                    c_buy_placed = ctx.Venue().PlaceOrder(buy).has_value();
                }
            }
        };

        struct RotSlot final : strategy::Strategy {
            strategy::SpotBook book{{"B/USD"}, Timeframe::kD1, {}, D("800")};
            bool placed = false;
            std::optional<types::Decimal> queued_free;
            std::optional<types::Decimal> queued_equity;
            std::string_view Name() const override { return "rot"; }
            Requirements Needs() const override {
                Requirements r;
                r.symbols = {"B/USD"};
                r.bar_timeframes = {Timeframe::kD1};
                r.warmup_bars = 2;
                return r;
            }
            void OnBar(strategy::Context& ctx, const types::Symbol&, Timeframe,
                       const types::Bar&) override {
                if (!placed) {
                    placed = true;
                    EXPECT_TRUE(
                        book.Place(ctx, "B/USD", types::Side::kBuy, D("7"))
                            .has_value());
                } else {
                    queued_free = book.FreeCash(ctx);
                    queued_equity = book.Equity(ctx);
                }
            }
            void OnFill(strategy::Context&, const types::Fill& fill) override {
                book.OnFill(fill);
            }
            void OnOrderUpdate(strategy::Context&,
                               const types::OrderStatus& st) override {
                book.OnOrderUpdate(st);
            }
        };

        auto core = std::make_unique<CoreSlot>();
        auto rot = std::make_unique<RotSlot>();
        CoreSlot* core_ptr = core.get();
        RotSlot* rot_ptr = rot.get();

        std::vector<strategy::RunnerSlot> slots;
        slots.push_back({"core", std::move(core), {}, nullptr});
        slots.push_back({"rot", std::move(rot), {}, nullptr});
        strategy::Runner runner(ds, pv, std::move(slots), {},
                                [&] { return now; });
        ASSERT_OK(runner.Begin());

        const auto feed_quote = [&](const char* sym) {
            types::Quote q;
            q.symbol = sym;
            q.bid = D("100");
            q.ask = D("100");
            q.bid_size = D("100");
            q.ask_size = D("100");
            q.received_time = now;
            pv->OnQuote(q);
        };
        feed_quote("A/USD");
        feed_quote("B/USD");
        feed_quote("C/USD");

        // Day 1 bars run under SetDeferMatching(true) (as in RunBacktest) so
        // the market sell (2 A/USD) and buy (7 B/USD) rest until Day 2's open.
        pv->SetDeferMatching(true);
        now = t0 + std::chrono::hours(24);
        ds->EmitBar("A/USD", Timeframe::kD1,
                    MakeRecentBar(t0, "100", "100", "100", "100"));
        ds->EmitBar("B/USD", Timeframe::kD1,
                    MakeRecentBar(t0, "100", "100", "100", "100"));
        ASSERT_TRUE(runner.Drain());

        // Queue B/USD's next bar #1, then lift SetDeferMatching and feed
        // opening quotes before Drain(): A/USD sell fills (#2, USD total
        // 1000 -> 1200) and B/USD buy fills (#3, USD total 1200 -> 500) while
        // both fills remain queued.
        now = t0 + std::chrono::hours(48);
        ds->EmitBar("B/USD", Timeframe::kD1,
                    MakeRecentBar(t0 + std::chrono::hours(24), "100", "100",
                                  "100", "100"));
        pv->SetDeferMatching(false);
        feed_quote("C/USD");
        feed_quote("A/USD");
        feed_quote("B/USD");

        ASSERT_TRUE(runner.Drain());
        ASSERT_TRUE(rot_ptr->queued_free.has_value());
        ASSERT_TRUE(rot_ptr->queued_equity.has_value());
        EXPECT_EQ(*rot_ptr->queued_free, D("100"));
        EXPECT_EQ(*rot_ptr->queued_equity, D("800"));
        EXPECT_EQ(core_ptr->avail_on_sell_fill, D("500"));
        EXPECT_TRUE(core_ptr->c_buy_placed);
        EXPECT_EQ(rot_ptr->book.Held("B/USD"), D("7"));
        runner.End();
    }

    // 2. Streaming non-locking venue: OCO buy partial fill (0.4 of 1.0 @ 100) +
    // sibling stop leg kCancelled queued before Drain(), plus short-covering
    // buy fill queued before Drain() under shorts = true.
    {
        class StreamSlotVenue final : public trading::TradingVenue {
           public:
            std::vector<types::Balance> balances;
            std::vector<types::Position> positions;
            trading::ExecutionCallback exec_cb;
            int next_id = 1;

            std::string_view Name() const override { return "fake_live"; }
            types::Result<types::OrderAcknowledgement> PlaceOrder(
                const types::OrderRequest&) override {
                types::OrderAcknowledgement ack;
                ack.order_id = "ord-" + std::to_string(next_id++);
                ack.state = types::OrderState::kNew;
                return ack;
            }
            types::Result<types::OcoAcknowledgement> PlaceOco(
                const types::OcoRequest&) override {
                types::OcoAcknowledgement ack;
                ack.limit.order_id = "oco-lim";
                ack.limit.state = types::OrderState::kNew;
                ack.stop.order_id = "oco-stp";
                ack.stop.state = types::OrderState::kNew;
                return ack;
            }
            types::Result<trading::CancelOutcome> CancelOrder(
                const std::string&) override {
                return trading::CancelOutcome::kCancelled;
            }
            types::Result<std::vector<std::string>> CancelAll() override {
                return std::vector<std::string>{};
            }
            types::Result<types::OrderStatus> GetOrder(
                const std::string&) override {
                return types::MakeError(ErrorCategory::kNotFound, "none");
            }
            types::Result<std::vector<types::OrderStatus>> GetOpenOrders()
                override {
                return std::vector<types::OrderStatus>{};
            }
            types::Result<std::vector<types::Fill>> GetFills(
                types::Timestamp) override {
                return std::vector<types::Fill>{};
            }
            types::Result<std::vector<types::Position>> GetPositions()
                override {
                return positions;
            }
            types::Result<std::vector<types::Balance>> GetBalances() override {
                return balances;
            }
            types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
                trading::ExecutionCallback cb) override {
                exec_cb = std::move(cb);
                struct Sub final : data::Subscription {
                    void Stop() override {}
                };
                return std::make_unique<Sub>();
            }
        };

        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->bars_by_symbol[{"A/USD", Timeframe::kH1}] = {
            MakeRecentBar(t0 - std::chrono::hours(1), "100", "100", "100",
                          "100")};
        auto sv = std::make_shared<StreamSlotVenue>();
        sv->balances = {{"USD", D("1000"), D("1000"), D("0")}};
        sv->positions = {{"A/USD", D("-2"), D("100"), D("0")}};

        struct Inspector final : strategy::Strategy {
            std::function<void(strategy::Context&)> on_bar;
            std::string_view Name() const override { return "insp"; }
            Requirements Needs() const override {
                Requirements r;
                r.symbols = {"A/USD"};
                r.bar_timeframes = {Timeframe::kH1};
                r.warmup_bars = 2;
                return r;
            }
            void OnBar(strategy::Context& ctx, const types::Symbol&, Timeframe,
                       const types::Bar&) override {
                if (on_bar) {
                    on_bar(ctx);
                }
            }
        };

        auto insp = std::make_unique<Inspector>();
        Inspector* insp_ptr = insp.get();
        strategy::RunnerOptions opts;
        trading::RiskLimits risk;
        risk.shorts = true;
        opts.risk = risk;
        strategy::Runner runner(ds, sv, std::move(insp), opts,
                                [&] { return t0; });
        ASSERT_OK(runner.Begin());
        ASSERT_TRUE(static_cast<bool>(sv->exec_cb));

        // Step A: Short -2 A/USD. Place Buy #1 (2 @ 100, covers short -> 0
        // reserved) and Buy #2 (3 @ 100, opens long -> 300 reserved) + Buy OCO
        // (1 @ limit 100 / stop 110 -> 110 reserved).
        std::string cover_id;
        insp_ptr->on_bar = [&](strategy::Context& ctx) {
            types::OrderRequest b1;
            b1.symbol = "A/USD";
            b1.side = types::Side::kBuy;
            b1.type = types::OrderType::kLimit;
            b1.quantity = D("2");
            b1.limit_price = D("100");
            auto a1 = ctx.Venue().PlaceOrder(b1);
            ASSERT_TRUE(a1.has_value());
            cover_id = a1->order_id;

            types::OrderRequest b2 = b1;
            b2.quantity = D("3");
            ASSERT_TRUE(ctx.Venue().PlaceOrder(b2).has_value());

            types::OcoRequest oco;
            oco.symbol = "A/USD";
            oco.side = types::Side::kBuy;
            oco.quantity = D("1");
            oco.limit_price = D("100");
            oco.stop_price = D("110");
            ASSERT_TRUE(ctx.Venue().PlaceOco(oco).has_value());
            // 1000 - 300 - 110 = 590.
            EXPECT_EQ(usd_available(ctx.Venue()), D("590"));
        };
        ds->EmitBar("A/USD", Timeframe::kH1,
                    MakeRecentBar(t0 + std::chrono::hours(1), "100", "100",
                                  "100", "100"));
        ASSERT_TRUE(runner.Drain());

        // Step B: Queue next bar #1, then before Drain() push:
        //  - Full fill of cover_id (2 @ 100 -> USD total drops by 200 to 800)
        //  - Partial fill of oco-lim (0.4 @ 100 -> USD total drops by 40 to
        //    760) + OrderStatus(oco-lim, kPartiallyFilled, 0.4) +
        //    OrderStatus(oco-stp, kCancelled, 0).
        // Remaining reserve must be 300 (Buy #2, since short_room is consumed
        // by undelivered cover_id!) + 0.6 x 110 = 66 (remaining open OCO leg!)
        // = 366 -> available = 760 - 366 = 394!
        types::Decimal observed_before_fill_delivery;
        insp_ptr->on_bar = [&](strategy::Context& ctx) {
            observed_before_fill_delivery = usd_available(ctx.Venue());
        };
        ds->EmitBar("A/USD", Timeframe::kH1,
                    MakeRecentBar(t0 + std::chrono::hours(2), "100", "100",
                                  "100", "100"));

        sv->balances = {{"USD", D("760"), D("760"), D("0")}};
        {
            trading::ExecutionUpdate u1;
            types::Fill f;
            f.fill_id = "cf-1";
            f.order_id = cover_id;
            f.symbol = "A/USD";
            f.side = types::Side::kBuy;
            f.quantity = D("2");
            f.price = D("100");
            f.fee_asset = "USD";
            f.time = t0;
            u1.fill = f;
            sv->exec_cb(u1);
        }
        {
            trading::ExecutionUpdate u2;
            types::Fill f;
            f.fill_id = "of-1";
            f.order_id = "oco-lim";
            f.symbol = "A/USD";
            f.side = types::Side::kBuy;
            f.quantity = D("0.4");
            f.price = D("100");
            f.fee_asset = "USD";
            f.time = t0;
            u2.fill = f;
            types::OrderStatus lim_st;
            lim_st.order_id = "oco-lim";
            lim_st.oco_id = "oco-1";
            lim_st.symbol = "A/USD";
            lim_st.side = types::Side::kBuy;
            lim_st.type = types::OrderType::kLimit;
            lim_st.quantity = D("1");
            lim_st.filled_quantity = D("0.4");
            lim_st.limit_price = D("100");
            lim_st.state = types::OrderState::kPartiallyFilled;
            u2.order = lim_st;
            sv->exec_cb(u2);
        }
        {
            trading::ExecutionUpdate u3;
            types::OrderStatus stp_st;
            stp_st.order_id = "oco-stp";
            stp_st.oco_id = "oco-1";
            stp_st.symbol = "A/USD";
            stp_st.side = types::Side::kBuy;
            stp_st.type = types::OrderType::kStop;
            stp_st.quantity = D("1");
            stp_st.stop_price = D("110");
            stp_st.state = types::OrderState::kCancelled;
            u3.order = stp_st;
            sv->exec_cb(u3);
        }

        ASSERT_TRUE(runner.Drain());
        EXPECT_EQ(observed_before_fill_delivery, D("394"));
        runner.End();
    }

    // 3. Pre-active WS execution beating PlaceOrder, synchronous partial fill
    // in PaperTradingVenue::PlaceOrder, unanswered buy fill before resolution,
    // empty-fill_id replay + per-symbol order IDs, OrderStatus(kFilled,
    // filled_quantity=0) ahead of Fill, and immediate kFilled ack + terminal
    // Note() ahead of Fill under shorts = true.
    {
        // 3a. PaperTradingVenue synchronous partial fill during PlaceOrder
        // (`cap_limit_fills_at_quote_size = true`): exec_cb fires BEFORE
        // PlaceOrder returns OrderAcknowledgement{kPartiallyFilled}.
        types::Timestamp now = t0;
        auto pds = std::make_shared<MultiSlotDataSource>();
        pds->bars_by_symbol[{"A/USD", Timeframe::kH1}] = {
            MakeRecentBar(t0 - std::chrono::hours(1), "100", "100", "100",
                          "100")};
        trading::PaperOptions popts;
        popts.initial_balances = {{"USD", D("1000")}};
        popts.maker_fee_rate = D("0");
        popts.taker_fee_rate = D("0");
        popts.cap_limit_fills_at_quote_size = true;
        auto pv = std::make_shared<trading::PaperTradingVenue>(
            pds, popts, [&] { return now; });
        types::Quote touch;
        touch.symbol = "A/USD";
        touch.bid = D("99");
        touch.ask = D("100");
        touch.bid_size = D("4");
        touch.ask_size = D("4");
        touch.received_time = now;
        pv->OnQuote(touch);

        struct SyncPartial7 final : strategy::Strategy {
            types::Decimal avail_after;
            types::Decimal vfilled_after;
            std::string_view Name() const override { return "sp7"; }
            Requirements Needs() const override {
                Requirements r;
                r.symbols = {"A/USD"};
                r.bar_timeframes = {Timeframe::kH1};
                r.warmup_bars = 2;
                return r;
            }
            void OnBar(strategy::Context& ctx, const types::Symbol&, Timeframe,
                       const types::Bar&) override {
                types::OrderRequest lim;
                lim.symbol = "A/USD";
                lim.side = types::Side::kBuy;
                lim.type = types::OrderType::kLimit;
                lim.quantity = D("7");
                lim.limit_price = D("100");
                auto ack = ctx.Venue().PlaceOrder(lim);
                ASSERT_TRUE(ack.has_value());
                EXPECT_EQ(ack->state, types::OrderState::kPartiallyFilled);
                vfilled_after = ctx.VenueFilled("A/USD", ack->order_id);
                auto bals = ctx.Venue().GetBalances();
                ASSERT_TRUE(bals.has_value());
                for (const auto& b : *bals) {
                    if (b.asset == "USD") {
                        avail_after = b.available;
                    }
                }
            }
        };
        auto sp = std::make_unique<SyncPartial7>();
        SyncPartial7* sp_ptr = sp.get();
        strategy::Runner prunner(pds, pv, std::move(sp), {},
                                 [&] { return now; });
        ASSERT_OK(prunner.Begin());
        pv->OnQuote(touch);
        pds->EmitBar("A/USD", Timeframe::kH1,
                     MakeRecentBar(t0, "100", "100", "100", "100"));
        ASSERT_TRUE(prunner.Drain());
        EXPECT_EQ(sp_ptr->vfilled_after, D("4"));
        EXPECT_EQ(sp_ptr->avail_after, D("300"));
        prunner.End();
    }

    {
        // 3b. Live venue races:
        //  - WS fill + kFilled pushed INSIDE PlaceOrder before returning kNew;
        //  - Unanswered (kTimeout) buy receiving WS fill before resolution;
        //  - Reconnect replay of empty-fill_id partial fill + per-symbol ID "1"
        //    on A/USD and B/USD;
        //  - Immediate kFilled ack (mAwaitingFill) and OrderStatus(kFilled,
        //    filled_quantity=0) delivered ahead of Fill under shorts = true.
        class RaceVenue final : public trading::TradingVenue {
           public:
            std::vector<types::Balance> balances;
            std::vector<types::Position> positions;
            trading::ExecutionCallback exec_cb;
            std::function<types::Result<types::OrderAcknowledgement>(
                const types::OrderRequest&)>
                on_place;

            std::string_view Name() const override { return "race_live"; }
            types::Result<types::OrderAcknowledgement> PlaceOrder(
                const types::OrderRequest& req) override {
                return on_place(req);
            }
            types::Result<trading::CancelOutcome> CancelOrder(
                const std::string&) override {
                return trading::CancelOutcome::kCancelled;
            }
            types::Result<std::vector<std::string>> CancelAll() override {
                return std::vector<std::string>{};
            }
            types::Result<types::OrderStatus> GetOrder(
                const std::string&) override {
                return types::MakeError(ErrorCategory::kNotFound, "none");
            }
            types::Result<std::vector<types::OrderStatus>> GetOpenOrders()
                override {
                return std::vector<types::OrderStatus>{};
            }
            types::Result<std::vector<types::Fill>> GetFills(
                types::Timestamp) override {
                return std::vector<types::Fill>{};
            }
            types::Result<std::vector<types::Position>> GetPositions()
                override {
                return positions;
            }
            types::Result<std::vector<types::Balance>> GetBalances() override {
                return balances;
            }
            types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
                trading::ExecutionCallback cb) override {
                exec_cb = std::move(cb);
                struct Sub final : data::Subscription {
                    void Stop() override {}
                };
                return std::make_unique<Sub>();
            }
        };

        auto ds = std::make_shared<MultiSlotDataSource>();
        for (const char* sym : {"A/USD", "B/USD"}) {
            ds->bars_by_symbol[{sym, Timeframe::kH1}] = {
                MakeRecentBar(t0 - std::chrono::hours(1), "100", "100", "100",
                              "100")};
        }
        auto rv = std::make_shared<RaceVenue>();
        rv->balances = {{"USD", D("1000"), D("1000"), D("0")}};
        rv->positions = {{"A/USD", D("-2"), D("100"), D("0")}};

        struct Driver final : strategy::Strategy {
            std::function<void(strategy::Context&)> on_bar;
            std::function<void(strategy::Context&, const types::OrderStatus&)>
                on_update;
            std::string_view Name() const override { return "drv"; }
            Requirements Needs() const override {
                Requirements r;
                r.symbols = {"A/USD", "B/USD"};
                r.bar_timeframes = {Timeframe::kH1};
                r.warmup_bars = 2;
                return r;
            }
            void OnBar(strategy::Context& ctx, const types::Symbol&, Timeframe,
                       const types::Bar&) override {
                if (on_bar) {
                    on_bar(ctx);
                }
            }
            void OnOrderUpdate(strategy::Context& ctx,
                               const types::OrderStatus& st) override {
                if (on_update) {
                    on_update(ctx, st);
                }
            }
        };

        auto drv = std::make_unique<Driver>();
        Driver* drv_ptr = drv.get();
        strategy::RunnerOptions opts;
        trading::RiskLimits risk;
        risk.shorts = true;
        opts.risk = risk;
        strategy::Runner runner(ds, rv, std::move(drv), opts,
                                [&] { return t0; });
        ASSERT_OK(runner.Begin());

        // (i) WS fill + kFilled pushed INSIDE PlaceOrder before returning kNew
        // (short-covering buy of 2 A/USD @ 100, USD total 1000 -> 800),
        // followed immediately by a long-opening buy of 3 A/USD @ 100 (kNew):
        // available must be 800 - 300 = 500 (neither double-deducting the 200
        // WS fill NOR reusing short_room = 2!).
        int call = 0;
        rv->on_place = [&](const types::OrderRequest& req)
            -> types::Result<types::OrderAcknowledgement> {
            ++call;
            if (call == 1) {
                rv->balances = {{"USD", D("800"), D("800"), D("0")}};
                trading::ExecutionUpdate u;
                types::Fill f;
                f.fill_id = "early-f1";
                f.order_id = "early-1";
                f.client_order_id = req.client_order_id;
                f.symbol = "A/USD";
                f.side = types::Side::kBuy;
                f.quantity = D("2");
                f.price = D("100");
                f.fee_asset = "USD";
                f.time = t0;
                u.fill = f;
                types::OrderStatus st;
                st.order_id = "early-1";
                st.symbol = "A/USD";
                st.side = types::Side::kBuy;
                st.state = types::OrderState::kFilled;
                u.order = st;
                rv->exec_cb(u);
                return types::OrderAcknowledgement{
                    "early-1", req.client_order_id, types::OrderState::kNew,
                    t0};
            }
            return types::OrderAcknowledgement{
                "long-2", req.client_order_id, types::OrderState::kNew, t0};
        };

        drv_ptr->on_bar = [&](strategy::Context& ctx) {
            types::OrderRequest b1;
            b1.symbol = "A/USD";
            b1.side = types::Side::kBuy;
            b1.type = types::OrderType::kLimit;
            b1.quantity = D("2");
            b1.limit_price = D("100");
            auto a1 = ctx.Venue().PlaceOrder(b1);
            ASSERT_TRUE(a1.has_value());
            EXPECT_EQ(ctx.VenueFilled("A/USD", "early-1"), D("2"));
            EXPECT_EQ(usd_available(ctx.Venue()), D("800"));

            types::OrderRequest b2 = b1;
            b2.quantity = D("3");
            ASSERT_TRUE(ctx.Venue().PlaceOrder(b2).has_value());
            EXPECT_EQ(usd_available(ctx.Venue()), D("500"));
        };
        ds->EmitBar("A/USD", Timeframe::kH1,
                    MakeRecentBar(t0, "100", "100", "100", "100"));
        ASSERT_TRUE(runner.Drain());

        // (ii) OrderStatus("long-2", kFilled, filled_quantity = 0) delivered
        // ahead of Fill("long-2"): VenueFilled("A/USD", "long-2") must be 3 and
        // reserve drops to 0. Also place per-symbol ID "1" on A/USD (2 @ 100)
        // and B/USD (2 @ 100) + an unanswered buy on B/USD (1 @ 100, kTimeout).
        rv->balances = {{"USD", D("500"), D("500"), D("0")}};
        int step2_call = 0;
        std::string unans_cid;
        rv->on_place = [&](const types::OrderRequest& req)
            -> types::Result<types::OrderAcknowledgement> {
            ++step2_call;
            if (step2_call <= 2) {
                return types::OrderAcknowledgement{
                    "1", req.client_order_id, types::OrderState::kNew, t0};
            }
            unans_cid = req.client_order_id;
            return types::MakeError(ErrorCategory::kTimeout, "timed out");
        };

        types::Decimal vfilled_on_zero_qty_kfilled;
        drv_ptr->on_update = [&](strategy::Context& ctx,
                                 const types::OrderStatus& st) {
            if (st.order_id == "long-2") {
                vfilled_on_zero_qty_kfilled =
                    ctx.VenueFilled("A/USD", "long-2");
            }
        };
        drv_ptr->on_bar = [&](strategy::Context& ctx) {
            types::OrderRequest a_ord;
            a_ord.symbol = "A/USD";
            a_ord.side = types::Side::kBuy;
            a_ord.type = types::OrderType::kLimit;
            a_ord.quantity = D("2");
            a_ord.limit_price = D("100");
            ASSERT_TRUE(ctx.Venue().PlaceOrder(a_ord).has_value());

            types::OrderRequest b_ord = a_ord;
            b_ord.symbol = "B/USD";
            ASSERT_TRUE(ctx.Venue().PlaceOrder(b_ord).has_value());

            types::OrderRequest b_unans = b_ord;
            b_unans.quantity = D("1");
            b_unans.client_order_id = "cid-unans-b";
            EXPECT_FALSE(ctx.Venue().PlaceOrder(b_unans).has_value());
            // 500 - 200 (A#1) - 200 (B#1) - 100 (B unans) = 0.
            EXPECT_EQ(usd_available(ctx.Venue()), D("0"));
        };
        {
            trading::ExecutionUpdate u;
            types::OrderStatus st;
            st.order_id = "long-2";
            st.symbol = "A/USD";
            st.side = types::Side::kBuy;
            st.state = types::OrderState::kFilled;
            st.filled_quantity = D("0");
            u.order = st;
            rv->exec_cb(u);
        }
        ds->EmitBar("A/USD", Timeframe::kH1,
                    MakeRecentBar(t0 + std::chrono::hours(1), "100", "100",
                                  "100", "100"));
        ASSERT_TRUE(runner.Drain());
        EXPECT_EQ(vfilled_on_zero_qty_kfilled, D("3"));

        // (iii) Before Drain():
        //  - Replay empty-fill_id partial fill of 1 (of 2) on A/USD order "1"
        //    TWICE: must NOT double-count to 2/2 or close A/USD "1" (still 100
        //    reserved on A/USD "1");
        //  - Close A/USD "1" in full via fill_id "a1-f2": must NOT close B/USD
        //    order "1" (B/USD "1" still reserves 200);
        //  - Push WS fill for unanswered B/USD buy (`cid-unans-b`, 1 @ 100):
        //    must stop reserving the 100 unanswered buy before Drain()!
        // Venue USD total after A#1 (200) + B_unans (100) filled = 500 - 300 =
        // 200; only B/USD "1" (200) remains open -> available = 0 after first
        // partial (total 400 - A#1 rem 100 - B#1 200 - B_unans 100 = 0), and
        // let's check exact mid-queue balances!
        types::Decimal avail_after_empty_replay_and_unans;
        drv_ptr->on_bar = [&](strategy::Context& ctx) {
            avail_after_empty_replay_and_unans = usd_available(ctx.Venue());
        };
        ds->EmitBar("B/USD", Timeframe::kH1,
                    MakeRecentBar(t0 + std::chrono::hours(2), "100", "100",
                                  "100", "100"));
        // Venue filled 1 of 2 on A/USD "1" (100) + 1 of 1 on B_unans (100) ->
        // USD total = 500 - 200 = 300. Open reserves left: A/USD "1" remaining
        // 1 (100) + B/USD "1" remaining 2 (200) = 300. Let's bump total to 600
        // so available = 600 - 300 = 300 (would be 400 if empty fill_id
        // double-counted A/USD "1" as closed, 200 if B_unans double-deducted,
        // or 500 if A/USD "1" closed B/USD "1"!).
        rv->balances = {{"USD", D("600"), D("600"), D("0")}};
        for (int rep = 0; rep < 2; ++rep) {
            trading::ExecutionUpdate u;
            types::Fill f;
            f.order_id = "1";
            f.symbol = "A/USD";
            f.side = types::Side::kBuy;
            f.quantity = D("1");
            f.price = D("100");
            f.fee_asset = "USD";
            f.time = t0;
            u.fill = f;  // empty fill_id replayed twice!
            rv->exec_cb(u);
        }
        {
            trading::ExecutionUpdate u;
            types::Fill f;
            f.fill_id = "unans-f1";
            f.order_id = "b-real-99";
            f.client_order_id = unans_cid;
            f.symbol = "B/USD";
            f.side = types::Side::kBuy;
            f.quantity = D("1");
            f.price = D("100");
            f.fee_asset = "USD";
            f.time = t0;
            u.fill = f;
            rv->exec_cb(u);
        }
        ASSERT_TRUE(runner.Drain());
        EXPECT_EQ(avail_after_empty_replay_and_unans, D("300"));

        // Now close A/USD "1" completely before Drain(), while B/USD "1" (same
        // order_id "1"!) remains open: B/USD "1" must STILL reserve 200!
        types::Decimal avail_after_a1_closed;
        drv_ptr->on_bar = [&](strategy::Context& ctx) {
            avail_after_a1_closed = usd_available(ctx.Venue());
        };
        ds->EmitBar("B/USD", Timeframe::kH1,
                    MakeRecentBar(t0 + std::chrono::hours(3), "100", "100",
                                  "100", "100"));
        rv->balances = {{"USD", D("500"), D("500"), D("0")}};
        {
            trading::ExecutionUpdate u;
            types::OrderStatus st;
            st.order_id = "1";
            st.symbol = "A/USD";
            st.side = types::Side::kBuy;
            st.state = types::OrderState::kFilled;
            st.filled_quantity = D("2");
            u.order = st;
            rv->exec_cb(u);
        }
        ASSERT_TRUE(runner.Drain());
        EXPECT_EQ(avail_after_a1_closed, D("300"));  // 500 - 200 (B/USD "1")
        runner.End();
    }

    {
        // 3c. Immediate kFilled ack (mAwaitingFill, not mActive) under
        // shorts = true consumes short_room immediately before Drain() delivers
        // its fill, plus polling venue (StreamExecutions unimplemented) updates
        // NoteFillPoll / QueuePolled cleanly.
        auto ds = std::make_shared<MultiSlotDataSource>();
        ds->bars_by_symbol[{"A/USD", Timeframe::kH1}] = {
            MakeRecentBar(t0 - std::chrono::hours(1), "100", "100", "100",
                          "100")};
        auto fv = std::make_shared<ThreadSafeSlotVenue>();
        fv->balances = {{"USD", D("1000"), D("1000"), D("0")}};
        fv->positions = {{"A/USD", D("-2"), D("100"), D("0")}};

        class ImmediateCoverVenue final : public trading::TradingVenue {
           public:
            explicit ImmediateCoverVenue(
                std::shared_ptr<ThreadSafeSlotVenue> base)
                : mBase(std::move(base)) {}
            bool first_immediate = true;
            std::string_view Name() const override { return "poll_live"; }
            types::Result<types::OrderAcknowledgement> PlaceOrder(
                const types::OrderRequest& req) override {
                if (first_immediate) {
                    first_immediate = false;
                    mBase->balances = {{"USD", D("800"), D("800"), D("0")}};
                    types::Fill f;
                    f.fill_id = "imm-f1";
                    f.order_id = "imm-1";
                    f.symbol = req.symbol;
                    f.side = req.side;
                    f.quantity = req.quantity;
                    f.price = D("100");
                    f.fee_asset = "USD";
                    f.time =
                        types::FromEpochSeconds(std::int64_t{100} * 3600);
                    mBase->fills.push_back(f);
                    return types::OrderAcknowledgement{
                        "imm-1", req.client_order_id,
                        types::OrderState::kFilled, f.time};
                }
                return mBase->PlaceOrder(req);
            }
            types::Result<trading::CancelOutcome> CancelOrder(
                const std::string& id) override {
                return mBase->CancelOrder(id);
            }
            types::Result<std::vector<std::string>> CancelAll() override {
                return mBase->CancelAll();
            }
            types::Result<types::OrderStatus> GetOrder(
                const std::string& id) override {
                return mBase->GetOrder(id);
            }
            types::Result<std::vector<types::OrderStatus>> GetOpenOrders()
                override {
                return mBase->GetOpenOrders();
            }
            types::Result<std::vector<types::Fill>> GetFills(
                types::Timestamp since) override {
                return mBase->GetFills(since);
            }
            types::Result<std::vector<types::Position>> GetPositions()
                override {
                return mBase->GetPositions();
            }
            types::Result<std::vector<types::Balance>> GetBalances() override {
                return mBase->GetBalances();
            }

           private:
            std::shared_ptr<ThreadSafeSlotVenue> mBase;
        };

        auto icv = std::make_shared<ImmediateCoverVenue>(fv);
        struct CoverCheck final : strategy::Strategy {
            types::Decimal avail_before_fill_drain;
            types::Decimal vfilled_imm;
            std::string_view Name() const override { return "cc"; }
            Requirements Needs() const override {
                Requirements r;
                r.symbols = {"A/USD"};
                r.bar_timeframes = {Timeframe::kH1};
                r.warmup_bars = 2;
                return r;
            }
            void OnBar(strategy::Context& ctx, const types::Symbol&, Timeframe,
                       const types::Bar&) override {
                // Buy #1 (2 @ market) gets immediate kFilled ack -> goes to
                // mAwaitingFill (not mActive). Buy #2 (3 @ 100 limit) opens
                // long and must reserve all 300 -> available = 800 - 300 = 500!
                types::OrderRequest b1;
                b1.symbol = "A/USD";
                b1.side = types::Side::kBuy;
                b1.type = types::OrderType::kMarket;
                b1.quantity = D("2");
                auto a1 = ctx.Venue().PlaceOrder(b1);
                ASSERT_TRUE(a1.has_value());
                vfilled_imm = ctx.VenueFilled("A/USD", a1->order_id);

                types::OrderRequest b2;
                b2.symbol = "A/USD";
                b2.side = types::Side::kBuy;
                b2.type = types::OrderType::kLimit;
                b2.quantity = D("3");
                b2.limit_price = D("100");
                ASSERT_TRUE(ctx.Venue().PlaceOrder(b2).has_value());
                auto bals = ctx.Venue().GetBalances();
                ASSERT_TRUE(bals.has_value());
                avail_before_fill_drain = (*bals)[0].available;
            }
        };
        auto cc = std::make_unique<CoverCheck>();
        CoverCheck* cc_ptr = cc.get();
        strategy::RunnerOptions opts;
        trading::RiskLimits risk;
        risk.shorts = true;
        opts.risk = risk;
        strategy::Runner runner(ds, icv, std::move(cc), opts,
                                [&] { return t0; });
        ASSERT_OK(runner.Begin());
        ds->EmitBar("A/USD", Timeframe::kH1,
                    MakeRecentBar(t0, "100", "100", "100", "100"));
        ASSERT_TRUE(runner.Drain());
        EXPECT_EQ(cc_ptr->vfilled_imm, D("2"));
        EXPECT_EQ(cc_ptr->avail_before_fill_drain, D("500"));
        runner.End();
    }
}

}  // namespace
