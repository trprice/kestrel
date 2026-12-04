#include "kestrel/strategy/runner.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "kestrel/trading/paper_trading_venue.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using namespace std::chrono_literals;
using kestrel::testing::D;
using strategy::LogContext;
using strategy::Requirements;
using types::ErrorCategory;
using types::Timeframe;

constexpr const char* kBtc = "BTC/USD";
constexpr const char* kEth = "ETH/USD";

types::Timestamp AtSec(std::int64_t sec) {
    return types::FromEpochSeconds(sec);
}

types::Bar BarAtSec(std::int64_t sec, int price = 100) {
    types::Bar bar;
    bar.open_time = AtSec(sec);
    bar.open = bar.high = bar.low = bar.close = types::Decimal::FromInt(price);
    return bar;
}

class LogCollector {
   public:
    LogContext::Sink MakeSink() {
        return [this](LogContext::Level level, std::string_view msg) {
            std::lock_guard lock(mMutex);
            mEntries.emplace_back(level, std::string(msg));
            mCv.notify_all();
        };
    }

    std::size_t Count(LogContext::Level level,
                      std::string_view needle = "") const {
        std::lock_guard lock(mMutex);
        std::size_t count = 0;
        for (const auto& [lvl, text] : mEntries) {
            if (lvl == level &&
                (needle.empty() || text.find(needle) != std::string::npos)) {
                ++count;
            }
        }
        return count;
    }

    bool Saw(LogContext::Level level, std::string_view needle) const {
        return Count(level, needle) > 0;
    }

    void Clear() {
        std::lock_guard lock(mMutex);
        mEntries.clear();
    }

   private:
    mutable std::mutex mMutex;
    std::condition_variable mCv;
    std::vector<std::pair<LogContext::Level, std::string>> mEntries;
};

struct StreamState {
    std::atomic<std::uint64_t> reconnects{0};
    std::atomic<int> stops{0};
    const void* identity = nullptr;
};

class FakeHealthSubscription final : public data::Subscription {
   public:
    explicit FakeHealthSubscription(std::shared_ptr<StreamState> state)
        : mState(std::move(state)) {}
    ~FakeHealthSubscription() override { Stop(); }

    void Stop() override {
        if (!mStopped.exchange(true)) {
            ++mState->stops;
        }
    }

    std::uint64_t ReconnectCount() const noexcept override {
        return mState->reconnects.load(std::memory_order_relaxed);
    }

    const void* StreamIdentity() const noexcept override {
        return mState->identity ? mState->identity : mState.get();
    }

   private:
    std::shared_ptr<StreamState> mState;
    std::atomic<bool> mStopped{false};
};

class HealthDataSource final : public data::DataSource {
   public:
    std::string_view Name() const override { return "health_fake"; }

    types::Result<std::vector<types::Bar>> GetBars(
        const types::Symbol&, Timeframe, types::Timestamp start,
        types::Timestamp end) override {
        std::vector<types::Bar> out;
        for (const auto& bar : history) {
            if (bar.open_time >= start && bar.open_time < end) {
                out.push_back(bar);
            }
        }
        return out;
    }

    types::Result<std::unique_ptr<data::Subscription>> StreamQuotes(
        const std::vector<std::string>&, data::QuoteCallback cb) override {
        std::lock_guard lock(cb_mutex);
        quote_cb = std::move(cb);
        return std::make_unique<FakeHealthSubscription>(quote_stream);
    }

    types::Result<std::unique_ptr<data::Subscription>> StreamBars(
        const std::vector<std::string>&, Timeframe tf,
        data::BarCallback cb) override {
        auto state = std::make_shared<StreamState>();
        if (const auto it = bar_identities.find(tf);
            it != bar_identities.end()) {
            state->identity = it->second;
        } else if (shared_bar_identity) {
            state->identity = shared_bar_identity;
        }
        {
            std::lock_guard lock(cb_mutex);
            bar_cbs[tf] = std::move(cb);
        }
        bar_streams[tf] = state;
        return std::make_unique<FakeHealthSubscription>(state);
    }

    types::Result<types::SymbolInfo> GetSymbolInfo(
        const types::Symbol& sym) override {
        return types::SymbolInfo{
            sym, D("0.01"), D("0.001"), D("0.001"), D("0")};
    }

    void EmitQuote(const types::Quote& q) {
        data::QuoteCallback cb;
        {
            std::lock_guard lock(cb_mutex);
            cb = quote_cb;
        }
        if (cb) {
            cb(q);
        }
    }

    void EmitBar(const types::Symbol& sym, Timeframe tf,
                 const types::Bar& bar) {
        data::BarCallback cb;
        {
            std::lock_guard lock(cb_mutex);
            const auto it = bar_cbs.find(tf);
            if (it != bar_cbs.end()) {
                cb = it->second;
            }
        }
        if (cb) {
            cb(sym, tf, bar);
        }
    }

    std::vector<types::Bar> history{BarAtSec(3600, 100)};
    std::shared_ptr<StreamState> quote_stream =
        std::make_shared<StreamState>();
    std::map<Timeframe, std::shared_ptr<StreamState>> bar_streams;
    const void* shared_bar_identity = nullptr;
    std::map<Timeframe, const void*> bar_identities;

   private:
    std::mutex cb_mutex;
    data::QuoteCallback quote_cb;
    std::map<Timeframe, data::BarCallback> bar_cbs;
};

class HealthVenue final : public kestrel::testing::RecordingVenue {
   public:
    HealthVenue() : RecordingVenue("health_venue") {}

    types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
        trading::ExecutionCallback callback) override {
        if (!pushes) {
            return kestrel::testing::RecordingVenue::StreamExecutions(
                std::move(callback));
        }
        {
            std::lock_guard lock(mPushMutex);
            pushed = std::move(callback);
        }
        if (pushes_live_on_subscribe) {
            Emit(trading::ExecutionUpdate{.live = true});
        }
        return std::make_unique<FakeHealthSubscription>(exec_stream);
    }

    void Emit(const trading::ExecutionUpdate& update) {
        trading::ExecutionCallback cb;
        {
            std::lock_guard lock(mPushMutex);
            cb = pushed;
        }
        if (cb) {
            cb(update);
        }
    }

    std::shared_ptr<StreamState> exec_stream =
        std::make_shared<StreamState>();

   private:
    std::mutex mPushMutex;
};

// Synchronizes with Runner::Run() loop turns without real-time sleeps.
class LoopGate {
   public:
    std::function<void()> Callback() {
        return [this] {
            std::lock_guard lock(mMutex);
            ++mTurns;
            mCv.notify_all();
        };
    }

    void NoteHandled() {
        std::lock_guard lock(mMutex);
        ++mHandled;
        mHandledTurn = mTurns;
        mCv.notify_all();
    }

    std::uint64_t Handled() const {
        std::lock_guard lock(mMutex);
        return mHandled;
    }

    bool WaitForTurn(std::uint64_t target) {
        std::unique_lock lock(mMutex);
        return mCv.wait_for(lock, 5s, [&] { return mTurns >= target; });
    }

    bool WaitForHandled(std::uint64_t target) {
        std::unique_lock lock(mMutex);
        return mCv.wait_for(lock, 5s, [&] {
            return mHandled >= target && mTurns > mHandledTurn;
        });
    }

   private:
    mutable std::mutex mMutex;
    std::condition_variable mCv;
    std::uint64_t mTurns = 0;
    std::uint64_t mHandled = 0;
    std::uint64_t mHandledTurn = 0;
};

class HealthStrategy final : public strategy::Strategy {
   public:
    std::string_view Name() const override { return "health_strategy"; }
    Requirements Needs() const override { return needs; }

    void OnStart(strategy::Context& ctx) override {
        if (on_start) {
            on_start(ctx);
        }
    }

    void OnBar(strategy::Context& ctx, const types::Symbol& sym, Timeframe tf,
               const types::Bar& bar) override {
        if (on_bar) {
            on_bar(ctx, sym, tf, bar);
        }
        if (gate) {
            gate->NoteHandled();
        }
    }

    void OnQuote(strategy::Context& ctx, const types::Quote& q) override {
        if (on_quote) {
            on_quote(ctx, q);
        }
        if (gate) {
            gate->NoteHandled();
        }
    }

    void OnFill(strategy::Context& ctx, const types::Fill& f) override {
        if (on_fill) {
            on_fill(ctx, f);
        }
        if (gate) {
            gate->NoteHandled();
        }
    }

    void OnOrderUpdate(strategy::Context& ctx,
                       const types::OrderStatus& st) override {
        if (on_order_update) {
            on_order_update(ctx, st);
        }
        if (gate) {
            gate->NoteHandled();
        }
    }

    Requirements needs;
    LoopGate* gate = nullptr;
    std::function<void(strategy::Context&)> on_start;
    std::function<void(strategy::Context&, const types::Symbol&, Timeframe,
                       const types::Bar&)>
        on_bar;
    std::function<void(strategy::Context&, const types::Quote&)> on_quote;
    std::function<void(strategy::Context&, const types::Fill&)> on_fill;
    std::function<void(strategy::Context&, const types::OrderStatus&)>
        on_order_update;
};

types::Quote MakeQuote(const char* symbol, types::Timestamp received,
                       std::optional<types::Timestamp> exchange,
                       const char* bid = "100.00") {
    types::Quote q;
    q.symbol = symbol;
    q.venue = "health_fake";
    q.received_time = received;
    q.exchange_time = exchange;
    q.bid = D(bid);
    q.ask = D("100.10");
    return q;
}

TEST(RunnerHealthTest,
     SumsIndependentStreamReconnectsLogsProgressAndEndSummary) {
    LogCollector logs;
    LoopGate gate;
    std::atomic<std::int64_t> now_sec{10'000};
    auto clock = [&] { return AtSec(now_sec.load()); };

    auto data = std::make_shared<HealthDataSource>();
    auto venue = std::make_shared<HealthVenue>();
    venue->pushes = true;

    auto strat_owner = std::make_unique<HealthStrategy>();
    strat_owner->gate = &gate;
    strat_owner->needs.symbols = {kBtc};
    strat_owner->needs.quotes = true;
    strat_owner->needs.bar_timeframes = {Timeframe::kM1};
    strat_owner->needs.warmup_bars = 0;

    strategy::RunnerOptions opts;
    opts.fill_poll_interval = 0ms;
    opts.fill_backstop_interval = 0ms;
    opts.holdings_check_interval = 0ms;
    opts.stale_quote_warning = 0ms;
    opts.quote_stream_down = 0ms;
    opts.late_bar_error = 0ms;
    opts.log = LogContext("health_strategy", logs.MakeSink());

    strategy::Runner runner(data, venue, std::move(strat_owner), opts, clock);
    runner.SetLoopCallback(gate.Callback(), 30s);

    std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
    ASSERT_TRUE(gate.WaitForTurn(1));
    EXPECT_EQ(runner.StreamReconnects(), 0u);

    // 1st reconnect on quote stream; advance clock >= 1 s so CheckStreams runs.
    data->quote_stream->reconnects.store(1);
    now_sec.store(10'002);
    data->EmitQuote(MakeQuote(kBtc, AtSec(10'002), AtSec(10'002)));
    ASSERT_TRUE(gate.WaitForHandled(1));

    EXPECT_EQ(runner.StreamReconnects(), 1u);
    EXPECT_EQ(logs.Count(LogContext::Level::kInfo,
                         "stream reconnected (1 new, 1 total)"),
              1u);

    // Unchanged reconnect count on next event does not log again.
    now_sec.store(10'004);
    data->EmitQuote(MakeQuote(kBtc, AtSec(10'004), AtSec(10'004)));
    ASSERT_TRUE(gate.WaitForHandled(2));
    EXPECT_EQ(logs.Count(LogContext::Level::kInfo, "stream reconnected"), 1u);

    // Simultaneous bar + execution reconnects sum across independent streams.
    data->bar_streams.at(Timeframe::kM1)->reconnects.store(1);
    venue->exec_stream->reconnects.store(2);
    now_sec.store(10'006);
    data->EmitQuote(MakeQuote(kBtc, AtSec(10'006), AtSec(10'006)));
    ASSERT_TRUE(gate.WaitForHandled(3));

    EXPECT_EQ(runner.StreamReconnects(), 4u);
    EXPECT_EQ(logs.Count(LogContext::Level::kInfo,
                         "stream reconnected (3 new, 4 total)"),
              1u);

    runner.Stop();
    run_thread.join();

    // Preserved after End() clears active subscriptions, and logged in summary.
    EXPECT_EQ(runner.StreamReconnects(), 4u);
    EXPECT_TRUE(logs.Saw(
        LogContext::Level::kInfo,
        "stream summary: 4 reconnect(s), 0 conflated quote(s), 0 dropped "
        "bar(s)"));
}

TEST(RunnerHealthTest,
     DeduplicatesSharedStreamIdentityAcrossQuoteBarAndExecutionSubscriptions) {
    LogCollector logs;
    LoopGate gate;
    std::atomic<std::int64_t> now_sec{20'000};
    auto clock = [&] { return AtSec(now_sec.load()); };

    const int shared_tag = 42;
    const int poller_tag = 99;

    auto data = std::make_shared<HealthDataSource>();
    data->quote_stream->identity = &shared_tag;
    data->bar_identities[Timeframe::kM5] = &shared_tag;
    data->bar_identities[Timeframe::kD1] = &poller_tag;

    auto venue = std::make_shared<HealthVenue>();
    venue->pushes = true;
    venue->exec_stream->identity = &shared_tag;

    auto strat_owner = std::make_unique<HealthStrategy>();
    strat_owner->gate = &gate;
    strat_owner->needs.symbols = {kBtc};
    strat_owner->needs.quotes = true;
    strat_owner->needs.bar_timeframes = {Timeframe::kM5, Timeframe::kD1};
    strat_owner->needs.warmup_bars = 0;

    strategy::RunnerOptions opts;
    opts.fill_poll_interval = 0ms;
    opts.fill_backstop_interval = 0ms;
    opts.holdings_check_interval = 0ms;
    opts.stale_quote_warning = 0ms;
    opts.quote_stream_down = 0ms;
    opts.late_bar_error = 0ms;
    opts.log = LogContext("health_strategy", logs.MakeSink());

    strategy::Runner runner(data, venue, std::move(strat_owner), opts, clock);
    runner.SetLoopCallback(gate.Callback(), 30s);

    std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
    ASSERT_TRUE(gate.WaitForTurn(1));

    // One physical reconnect on the shared Schwab-style connection updates all
    // three shared subscriptions to 2, while the daily poller stays at 0.
    data->quote_stream->reconnects.store(2);
    data->bar_streams.at(Timeframe::kM5)->reconnects.store(2);
    venue->exec_stream->reconnects.store(1);  // e.g. subscribed after 1st open
    now_sec.store(20'002);
    data->EmitQuote(MakeQuote(kBtc, AtSec(20'002), AtSec(20'002)));
    ASSERT_TRUE(gate.WaitForHandled(1));

    EXPECT_EQ(runner.StreamReconnects(), 2u);
    EXPECT_EQ(logs.Count(LogContext::Level::kInfo,
                         "stream reconnected (2 new, 2 total)"),
              1u);

    runner.Stop();
    run_thread.join();

    EXPECT_EQ(runner.StreamReconnects(), 2u);
    EXPECT_TRUE(logs.Saw(LogContext::Level::kInfo,
                         "stream summary: 2 reconnect(s)"));
}

TEST(RunnerHealthTest,
     WarnsWhenExchangeQuoteTimestampIsInLocalFutureEvenOnInitialSnapshot) {
    LogCollector logs;
    LoopGate gate;
    std::atomic<std::int64_t> now_sec{30'000};
    auto clock = [&] { return AtSec(now_sec.load()); };

    auto data = std::make_shared<HealthDataSource>();
    auto venue = std::make_shared<HealthVenue>();
    auto strat_owner = std::make_unique<HealthStrategy>();
    strat_owner->gate = &gate;
    strat_owner->needs.symbols = {kBtc};
    strat_owner->needs.quotes = true;

    strategy::RunnerOptions opts;
    opts.fill_poll_interval = 0ms;
    opts.holdings_check_interval = 0ms;
    opts.stale_quote_warning = 0ms;
    opts.quote_stream_down = 0ms;
    opts.clock_skew_warning = 5s;
    opts.log = LogContext("health_strategy", logs.MakeSink());

    strategy::Runner runner(data, venue, std::move(strat_owner), opts, clock);
    runner.SetLoopCallback(gate.Callback(), 30s);

    std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
    ASSERT_TRUE(gate.WaitForTurn(1));

    // Initial snapshot has exchange_time 8 s in local future -> warns at once.
    data->EmitQuote(MakeQuote(kBtc, AtSec(30'000), AtSec(30'008)));
    ASSERT_TRUE(gate.WaitForHandled(1));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn,
                         "local clock is 8 s behind the venue"),
              1u);

    // Another skewed quote does not spam a duplicate warning.
    now_sec.store(30'001);
    data->EmitQuote(MakeQuote(kBtc, AtSec(30'001), AtSec(30'010)));
    ASSERT_TRUE(gate.WaitForHandled(2));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 1u);

    // Carried-forward old exchange_time (bookTicker / size-only update) after
    // local clock reaches 30'010 must NOT falsely clear the active warning.
    now_sec.store(30'010);
    data->EmitQuote(MakeQuote(kBtc, AtSec(30'010), AtSec(30'010), "100.05"));
    ASSERT_TRUE(gate.WaitForHandled(3));
    EXPECT_EQ(logs.Count(LogContext::Level::kInfo, "clock skew cleared"), 0u);

    // Advancing exchange_time within threshold clears the warning once.
    now_sec.store(30'020);
    data->EmitQuote(MakeQuote(kBtc, AtSec(30'020), AtSec(30'019)));
    ASSERT_TRUE(gate.WaitForHandled(4));
    EXPECT_EQ(logs.Count(LogContext::Level::kInfo,
                         "clock skew cleared (venue timestamp within 5 s)"),
              1u);

    runner.Stop();
    run_thread.join();
}

TEST(RunnerHealthTest,
     IgnoresOldInitialOrReconnectSnapshotsAndWarnsOnFreshLocalAheadSkew) {
    LogCollector logs;
    LoopGate gate;
    std::atomic<std::int64_t> now_sec{40'000};
    auto clock = [&] { return AtSec(now_sec.load()); };

    auto data = std::make_shared<HealthDataSource>();
    auto venue = std::make_shared<HealthVenue>();
    auto strat_owner = std::make_unique<HealthStrategy>();
    strat_owner->gate = &gate;
    strat_owner->needs.symbols = {kBtc};
    strat_owner->needs.quotes = true;

    strategy::RunnerOptions opts;
    opts.fill_poll_interval = 0ms;
    opts.holdings_check_interval = 0ms;
    opts.stale_quote_warning = 0ms;
    opts.quote_stream_down = 0ms;
    opts.clock_skew_warning = 5s;
    opts.log = LogContext("health_strategy", logs.MakeSink());

    strategy::Runner runner(data, venue, std::move(strat_owner), opts, clock);
    runner.SetLoopCallback(gate.Callback(), 30s);

    std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
    ASSERT_TRUE(gate.WaitForTurn(1));

    // 1. Initial snapshot on illiquid symbol carries a 10-minute-old quote.
    data->EmitQuote(MakeQuote(kBtc, AtSec(40'000), AtSec(39'400)));
    ASSERT_TRUE(gate.WaitForHandled(1));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);

    // 2. Partial updates repeating or regressing exchange_time do not warn.
    now_sec.store(40'015);
    data->EmitQuote(MakeQuote(kBtc, AtSec(40'015), AtSec(39'400), "100.02"));
    ASSERT_TRUE(gate.WaitForHandled(2));
    data->EmitQuote(MakeQuote(kBtc, AtSec(40'016), AtSec(39'395), "100.03"));
    ASSERT_TRUE(gate.WaitForHandled(3));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);

    // 3. Reconnect snapshot carries a newer-but-still-resting 2-minute-old
    // timestamp: reconnect resets the baseline, so no false alarm.
    data->quote_stream->reconnects.store(1);
    now_sec.store(40'100);
    data->EmitQuote(MakeQuote(kBtc, AtSec(40'100), AtSec(39'980)));
    ASSERT_TRUE(gate.WaitForHandled(4));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);

    // 4. Strictly advancing live quote on the same connection reveals local
    // clock is 9 s ahead of the venue -> warns once.
    now_sec.store(40'110);
    data->EmitQuote(MakeQuote(kBtc, AtSec(40'110), AtSec(40'101)));
    ASSERT_TRUE(gate.WaitForHandled(5));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn,
                         "local clock is 9 s ahead of the venue"),
              1u);
    EXPECT_TRUE(logs.Saw(
        LogContext::Level::kWarn,
        "fills stamped before startup or the loss baseline can be missed"));

    // 5. Recovery when local clock aligns with venue again.
    now_sec.store(40'105);
    data->EmitQuote(MakeQuote(kBtc, AtSec(40'105), AtSec(40'104)));
    ASSERT_TRUE(gate.WaitForHandled(6));
    EXPECT_EQ(logs.Count(LogContext::Level::kInfo, "clock skew cleared"), 1u);

    runner.Stop();
    run_thread.join();
}

TEST(RunnerHealthTest,
     MultiSymbolSkewWarnsOnceWithoutOscillatingAndClearsWhenAllRecover) {
    LogCollector logs;
    LoopGate gate;
    std::atomic<std::int64_t> now_sec{50'000};
    auto clock = [&] { return AtSec(now_sec.load()); };

    auto data = std::make_shared<HealthDataSource>();
    auto venue = std::make_shared<HealthVenue>();
    auto strat_owner = std::make_unique<HealthStrategy>();
    strat_owner->gate = &gate;
    strat_owner->needs.symbols = {kBtc, kEth};
    strat_owner->needs.quotes = true;

    strategy::RunnerOptions opts;
    opts.fill_poll_interval = 0ms;
    opts.holdings_check_interval = 0ms;
    opts.stale_quote_warning = 0ms;
    opts.quote_stream_down = 0ms;
    opts.clock_skew_warning = 5s;
    opts.log = LogContext("health_strategy", logs.MakeSink());

    strategy::Runner runner(data, venue, std::move(strat_owner), opts, clock);
    runner.SetLoopCallback(gate.Callback(), 30s);

    std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
    ASSERT_TRUE(gate.WaitForTurn(1));

    // Seed baselines for both symbols.
    data->EmitQuote(MakeQuote(kBtc, AtSec(50'000), AtSec(50'000)));
    ASSERT_TRUE(gate.WaitForHandled(1));
    data->EmitQuote(MakeQuote(kEth, AtSec(50'000), AtSec(50'000)));
    ASSERT_TRUE(gate.WaitForHandled(2));

    // Both symbols advance with 8 s local-ahead skew -> only 1 warning logged.
    now_sec.store(50'010);
    data->EmitQuote(MakeQuote(kBtc, AtSec(50'010), AtSec(50'002)));
    ASSERT_TRUE(gate.WaitForHandled(3));
    data->EmitQuote(MakeQuote(kEth, AtSec(50'010), AtSec(50'002)));
    ASSERT_TRUE(gate.WaitForHandled(4));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 1u);

    // ETH recovers while BTC is still skewed -> does not clear yet.
    now_sec.store(50'012);
    data->EmitQuote(MakeQuote(kEth, AtSec(50'012), AtSec(50'011)));
    ASSERT_TRUE(gate.WaitForHandled(5));
    EXPECT_EQ(logs.Count(LogContext::Level::kInfo, "clock skew cleared"), 0u);

    // Another skewed BTC quote does not re-warn (no oscillation).
    data->EmitQuote(MakeQuote(kBtc, AtSec(50'012), AtSec(50'003)));
    ASSERT_TRUE(gate.WaitForHandled(6));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 1u);

    // BTC recovers too -> clears once.
    now_sec.store(50'015);
    data->EmitQuote(MakeQuote(kBtc, AtSec(50'015), AtSec(50'014)));
    ASSERT_TRUE(gate.WaitForHandled(7));
    EXPECT_EQ(logs.Count(LogContext::Level::kInfo, "clock skew cleared"), 1u);

    runner.Stop();
    run_thread.join();
}

TEST(RunnerHealthTest,
     DetectsClockSkewOnLivePushedExecutionFillsAndSkipsPaperVenue) {
    // 1. Live-style venue pushing executions on a bar-only strategy.
    {
        LogCollector logs;
        LoopGate gate;
        std::atomic<std::int64_t> now_sec{60'000};
        auto clock = [&] { return AtSec(now_sec.load()); };

        auto data = std::make_shared<HealthDataSource>();
        auto venue = std::make_shared<HealthVenue>();
        venue->pushes = true;

        auto strat_owner = std::make_unique<HealthStrategy>();
        strat_owner->gate = &gate;
        strat_owner->needs.symbols = {kBtc};
        strat_owner->needs.bar_timeframes = {Timeframe::kH1};
        strat_owner->needs.warmup_bars = 0;
        strat_owner->on_start = [](strategy::Context& ctx) {
            types::OrderRequest req;
            req.symbol = kBtc;
            req.side = types::Side::kBuy;
            req.type = types::OrderType::kLimit;
            req.quantity = D("0.1");
            req.limit_price = D("100");
            if (!ctx.Venue().PlaceOrder(req)) {
                ADD_FAILURE() << "PlaceOrder failed";
            }
        };

        strategy::RunnerOptions opts;
        opts.fill_poll_interval = 0ms;
        opts.fill_backstop_interval = 0ms;
        opts.holdings_check_interval = 0ms;
        opts.late_bar_error = 0ms;
        opts.clock_skew_warning = 5s;
        opts.log = LogContext("health_strategy", logs.MakeSink());

        strategy::Runner runner(data, venue, std::move(strat_owner), opts,
                                clock);
        runner.SetLoopCallback(gate.Callback(), 30s);

        std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
        ASSERT_TRUE(gate.WaitForTurn(1));

        // Pushed fill stamped 8 s earlier than local receipt (before Begin()!):
        // warns immediately on the first live fill.
        types::Fill skewed_fill;
        skewed_fill.fill_id = "fill-1";
        skewed_fill.order_id = "order-1";
        skewed_fill.symbol = kBtc;
        skewed_fill.side = types::Side::kBuy;
        skewed_fill.quantity = D("0.05");
        skewed_fill.price = D("100");
        skewed_fill.fee = D("0");
        skewed_fill.fee_asset = "USD";
        skewed_fill.time = AtSec(59'992);

        venue->Emit(trading::ExecutionUpdate{.fill = skewed_fill});
        ASSERT_TRUE(gate.WaitForHandled(1));
        EXPECT_EQ(logs.Count(LogContext::Level::kWarn,
                             "local clock is 8 s ahead of the venue"),
                  1u);

        // Next pushed fill within threshold clears the warning.
        now_sec.store(60'010);
        types::Fill ok_fill = skewed_fill;
        ok_fill.fill_id = "fill-2";
        ok_fill.time = AtSec(60'009);
        venue->Emit(trading::ExecutionUpdate{.fill = ok_fill});
        ASSERT_TRUE(gate.WaitForHandled(2));
        EXPECT_EQ(logs.Count(LogContext::Level::kInfo, "clock skew cleared"),
                  1u);

        runner.Stop();
        run_thread.join();
    }

    // 2. PaperTradingVenue with simulated report_latency_ms must NOT warn on
    // its own delayed execution reports.
    {
        LogCollector logs;
        LoopGate gate;
        std::atomic<std::int64_t> now_sec{70'000};
        auto clock = [&] { return AtSec(now_sec.load()); };

        auto data = std::make_shared<HealthDataSource>();
        trading::PaperOptions paper_opts;
        paper_opts.initial_balances = {{"USD", D("10000")}};
        paper_opts.report_latency = 8s;
        auto paper =
            std::make_shared<trading::PaperTradingVenue>(data, paper_opts,
                                                         clock);

        std::promise<void> filled;
        auto strat_owner = std::make_unique<HealthStrategy>();
        strat_owner->gate = &gate;
        strat_owner->needs.symbols = {kBtc};
        strat_owner->needs.quotes = true;
        bool placed = false;
        strat_owner->on_quote = [&](strategy::Context& ctx,
                                    const types::Quote&) {
            if (!placed) {
                placed = true;
                types::OrderRequest req;
                req.symbol = kBtc;
                req.side = types::Side::kBuy;
                req.type = types::OrderType::kMarket;
                req.quantity = D("0.1");
                if (!ctx.Venue().PlaceOrder(req)) {
                    ADD_FAILURE() << "PlaceOrder failed";
                }
            }
        };
        strat_owner->on_fill = [&](strategy::Context&, const types::Fill&) {
            filled.set_value();
        };

        strategy::RunnerOptions opts;
        opts.fill_poll_interval = 0ms;
        opts.fill_backstop_interval = 0ms;
        opts.holdings_check_interval = 0ms;
        opts.stale_quote_warning = 0ms;
        opts.quote_stream_down = 0ms;
        opts.clock_skew_warning = 5s;
        opts.log = LogContext("health_strategy", logs.MakeSink());

        strategy::Runner runner(data, paper, std::move(strat_owner), opts,
                                clock);
        runner.SetLoopCallback(gate.Callback(), 30s);

        std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
        ASSERT_TRUE(gate.WaitForTurn(1));

        // Quote at 70'000 triggers market buy (fill stamped at 70'000, held 8 s
        // by report_latency).
        data->EmitQuote(MakeQuote(kBtc, AtSec(70'000), AtSec(70'000)));
        ASSERT_TRUE(gate.WaitForHandled(1));

        // Advance clock to 70'009 and emit a healthy quote so PaperTradingVenue
        // flushes the 8-second-delayed fill report at 70'009.
        now_sec.store(70'009);
        data->EmitQuote(MakeQuote(kBtc, AtSec(70'009), AtSec(70'009)));
        ASSERT_EQ(filled.get_future().wait_for(5s), std::future_status::ready);
        ASSERT_TRUE(gate.WaitForHandled(3));

        runner.Stop();
        run_thread.join();
        EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);
    }
}

TEST(RunnerHealthTest,
     IgnoresForeignPushedFillsWhileWarningOnOwnedPastHorizonFills) {
    LogCollector logs;
    LoopGate gate;
    std::atomic<std::int64_t> now_sec{65'000};
    auto clock = [&] { return AtSec(now_sec.load()); };

    auto data = std::make_shared<HealthDataSource>();
    auto venue = std::make_shared<HealthVenue>();
    venue->pushes = true;
    venue->shared_account_fills = true;
    venue->client_id_prefix = "kst-run1-";
    venue->per_order_errors["unverified-77"] = ErrorCategory::kNetwork;

    auto strat_owner = std::make_unique<HealthStrategy>();
    strat_owner->gate = &gate;
    strat_owner->needs.symbols = {kBtc};
    strat_owner->needs.bar_timeframes = {Timeframe::kH1};
    strat_owner->needs.warmup_bars = 0;
    strat_owner->on_start = [](strategy::Context& ctx) {
        types::OrderRequest req;
        req.symbol = kBtc;
        req.side = types::Side::kBuy;
        req.type = types::OrderType::kLimit;
        req.quantity = D("0.5");
        req.limit_price = D("100");
        // "order-1", remembered as owned
        if (!ctx.Venue().PlaceOrder(req)) {
            ADD_FAILURE() << "PlaceOrder failed";
        }
    };

    strategy::RunnerOptions opts;
    opts.fill_poll_interval = 0ms;
    opts.fill_backstop_interval = 0ms;
    opts.holdings_check_interval = 0ms;
    opts.late_bar_error = 0ms;
    opts.clock_skew_warning = 5s;
    opts.log = LogContext("health_strategy", logs.MakeSink());

    strategy::Runner runner(data, venue, std::move(strat_owner), opts, clock);
    runner.SetLoopCallback(gate.Callback(), 30s);

    std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
    ASSERT_TRUE(gate.WaitForTurn(1));

    // 1. Pre-run foreign fill (e.g. Schwab ACCT_ACTIVITY 60 s catch-up window),
    // unverified fill, and past-horizon foreign fill must NOT trigger skew
    // warnings or latch mExecSkewed.
    types::Fill foreign_fill;
    foreign_fill.fill_id = "foreign-fill-1";
    foreign_fill.order_id = "foreign-order-99";
    foreign_fill.symbol = kBtc;
    foreign_fill.side = types::Side::kBuy;
    foreign_fill.quantity = D("0.05");
    foreign_fill.price = D("100");
    foreign_fill.fee = D("0");
    foreign_fill.fee_asset = "USD";
    foreign_fill.time = AtSec(64'955);  // 45 s before receipt

    types::Fill unverified_fill = foreign_fill;
    unverified_fill.fill_id = "unverified-fill-1";
    unverified_fill.order_id = "unverified-77";
    unverified_fill.time = AtSec(64'960);

    types::Fill old_foreign = foreign_fill;
    old_foreign.fill_id = "foreign-fill-old";
    old_foreign.time = AtSec(63'000);  // older than kSeenFillHorizon

    venue->Emit(trading::ExecutionUpdate{.fill = foreign_fill});
    venue->Emit(trading::ExecutionUpdate{.fill = unverified_fill});
    venue->Emit(trading::ExecutionUpdate{.fill = old_foreign});

    // Follow with a healthy owned fill: proves earlier events drained in FIFO
    // order and mExecSkewed was never latched ("clock skew cleared" stays 0).
    types::Fill owned_ok = foreign_fill;
    owned_ok.fill_id = "owned-fill-1";
    owned_ok.order_id = "order-1";
    owned_ok.time = AtSec(65'000);
    venue->Emit(trading::ExecutionUpdate{.fill = owned_ok});
    ASSERT_TRUE(gate.WaitForHandled(1));

    EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);
    EXPECT_EQ(logs.Count(LogContext::Level::kInfo, "clock skew cleared"), 0u);

    // 2. An owned fill stamped >10 minutes behind local clock (older than
    // mFillCursor - kSeenFillHorizon, so DeliverFill drops it) still warns!
    types::Fill owned_extreme = owned_ok;
    owned_extreme.fill_id = "owned-fill-extreme";
    owned_extreme.time = AtSec(64'000);  // 1000 s ahead skew (< horizon)
    venue->Emit(trading::ExecutionUpdate{.fill = owned_extreme});
    data->EmitBar(kBtc, Timeframe::kH1, BarAtSec(7'200, 101));
    ASSERT_TRUE(gate.WaitForHandled(2));

    EXPECT_EQ(logs.Count(LogContext::Level::kWarn,
                         "local clock is 1000 s ahead of the venue"),
              1u);

    runner.Stop();
    run_thread.join();
}

TEST(RunnerHealthTest,
     OutOfOrderOlderExchangeTimeDuringConflationDoesNotCorruptSkewReceipt) {
    LogCollector logs;
    LoopGate gate;
    std::atomic<std::int64_t> now_sec{92'000};
    auto clock = [&] { return AtSec(now_sec.load()); };

    auto data = std::make_shared<HealthDataSource>();
    auto venue = std::make_shared<HealthVenue>();

    std::mutex block_mutex;
    std::condition_variable block_cv;
    bool in_first_quote = false;
    bool release_first_quote = false;
    types::Quote second_delivered;

    auto strat_owner = std::make_unique<HealthStrategy>();
    strat_owner->gate = &gate;
    strat_owner->needs.symbols = {kBtc};
    strat_owner->needs.quotes = true;
    strat_owner->on_quote = [&](strategy::Context&, const types::Quote& q) {
        std::unique_lock lock(block_mutex);
        if (!in_first_quote) {
            in_first_quote = true;
            block_cv.notify_all();
            block_cv.wait(lock, [&] { return release_first_quote; });
            return;
        }
        second_delivered = q;
    };

    strategy::RunnerOptions opts;
    opts.fill_poll_interval = 0ms;
    opts.holdings_check_interval = 0ms;
    opts.stale_quote_warning = 0ms;
    opts.quote_stream_down = 0ms;
    opts.clock_skew_warning = 5s;
    opts.log = LogContext("health_strategy", logs.MakeSink());

    strategy::Runner runner(data, venue, std::move(strat_owner), opts, clock);
    runner.SetLoopCallback(gate.Callback(), 30s);

    std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
    ASSERT_TRUE(gate.WaitForTurn(1));

    // Q1 seeds baseline at 92'000 and blocks inside OnQuote.
    data->EmitQuote(MakeQuote(kBtc, AtSec(92'000), AtSec(92'000)));
    {
        std::unique_lock lock(block_mutex);
        ASSERT_TRUE(
            block_cv.wait_for(lock, 5s, [&] { return in_first_quote; }));
    }

    // While blocked, trade frame Q2 (exch=92'001, rx=92'001) arrives with 0 s
    // skew, followed 8 s later by quote frame Q3 carrying an older quote_time
    // (92'000 + 500 ms, rx=92'009). MergeFrom preserves Q3's quote fields for
    // the strategy, while skew tracking keeps Q2's monotonic (92'001, 92'001).
    now_sec.store(92'001);
    data->EmitQuote(MakeQuote(kBtc, AtSec(92'001), AtSec(92'001), "101"));
    now_sec.store(92'009);
    data->EmitQuote(
        MakeQuote(kBtc, AtSec(92'009), AtSec(92'000) + 500ms, "102"));
    now_sec.store(92'010);
    {
        std::lock_guard lock(block_mutex);
        release_first_quote = true;
    }
    block_cv.notify_all();

    ASSERT_TRUE(gate.WaitForHandled(2));
    EXPECT_EQ(runner.ConflatedQuotes(), 1u);
    EXPECT_EQ(second_delivered.bid, D("102"));
    EXPECT_EQ(second_delivered.exchange_time, AtSec(92'000) + 500ms);
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);

    // A subsequent quote at 92'000 + 800 ms is still older than Q2's 92'001, so
    // it does not advance the baseline or false-alarm either.
    now_sec.store(92'011);
    data->EmitQuote(
        MakeQuote(kBtc, AtSec(92'011), AtSec(92'000) + 800ms, "103"));
    ASSERT_TRUE(gate.WaitForHandled(3));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);

    runner.Stop();
    run_thread.join();
}

TEST(RunnerHealthTest,
     PreReconnectQueuedQuoteDrainedAfterReconnectDoesNotPoisonSnapshot) {
    LogCollector logs;
    LoopGate gate;
    std::atomic<std::int64_t> now_sec{40'000};
    auto clock = [&] { return AtSec(now_sec.load()); };

    auto data = std::make_shared<HealthDataSource>();
    auto venue = std::make_shared<HealthVenue>();

    std::mutex block_mutex;
    std::condition_variable block_cv;
    bool in_eth_quote = false;
    bool release_eth_quote = false;

    auto strat_owner = std::make_unique<HealthStrategy>();
    strat_owner->gate = &gate;
    strat_owner->needs.symbols = {kEth, kBtc};
    strat_owner->needs.quotes = true;
    strat_owner->on_quote = [&](strategy::Context&, const types::Quote& q) {
        if (q.symbol == kEth) {
            std::unique_lock lock(block_mutex);
            if (!in_eth_quote) {
                in_eth_quote = true;
                block_cv.notify_all();
                block_cv.wait(lock, [&] { return release_eth_quote; });
            }
        }
    };

    strategy::RunnerOptions opts;
    opts.fill_poll_interval = 0ms;
    opts.holdings_check_interval = 0ms;
    opts.stale_quote_warning = 0ms;
    opts.quote_stream_down = 0ms;
    opts.clock_skew_warning = 5s;
    opts.log = LogContext("health_strategy", logs.MakeSink());

    strategy::Runner runner(data, venue, std::move(strat_owner), opts, clock);
    runner.SetLoopCallback(gate.Callback(), 30s);

    std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
    ASSERT_TRUE(gate.WaitForTurn(1));

    // Hold Runner inside OnQuote(ETH) while reconnects == 0.
    data->EmitQuote(MakeQuote(kEth, AtSec(40'000), AtSec(40'000)));
    {
        std::unique_lock lock(block_mutex);
        ASSERT_TRUE(block_cv.wait_for(lock, 5s, [&] { return in_eth_quote; }));
    }

    // Queue pre-reconnect BTC quote Q1 (exch=39'400) at reconnects == 0, then
    // advance reconnects to 1 BEFORE Runner drains Q1.
    data->EmitQuote(MakeQuote(kBtc, AtSec(40'000), AtSec(39'400)));
    data->quote_stream->reconnects.store(1);
    {
        std::lock_guard lock(block_mutex);
        release_eth_quote = true;
    }
    block_cv.notify_all();
    ASSERT_TRUE(gate.WaitForHandled(2));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);

    // Post-reconnect resting BTC snapshot Q2 (exch=39'980 > 39'400, rx=40'100)
    // arrives on reconnect epoch 1 -> treated as new snapshot, no false alarm.
    now_sec.store(40'100);
    data->EmitQuote(MakeQuote(kBtc, AtSec(40'100), AtSec(39'980)));
    ASSERT_TRUE(gate.WaitForHandled(3));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);

    // Advancing live BTC quote Q3 on epoch 1 still catches real local-ahead
    // skew.
    now_sec.store(40'110);
    data->EmitQuote(MakeQuote(kBtc, AtSec(40'110), AtSec(40'101)));
    ASSERT_TRUE(gate.WaitForHandled(4));
    EXPECT_EQ(logs.Count(LogContext::Level::kWarn,
                         "local clock is 9 s ahead of the venue"),
              1u);

    runner.Stop();
    run_thread.join();
}

TEST(RunnerHealthTest,
     NeverWarnsDuringDrainBacktestsOrWhenDisabledAndUsesWireReceiptTime) {
    // 1. Drain()-driven backtest never fires clock-skew warnings even with
    // default clock_skew_warning = 5 s.
    {
        LogCollector logs;
        std::atomic<std::int64_t> now_sec{80'000};
        auto clock = [&] { return AtSec(now_sec.load()); };

        auto data = std::make_shared<HealthDataSource>();
        auto venue = std::make_shared<HealthVenue>();
        venue->pushes = true;

        auto strat_owner = std::make_unique<HealthStrategy>();
        strat_owner->needs.symbols = {kBtc};
        strat_owner->needs.quotes = true;

        strategy::RunnerOptions opts;
        opts.log = LogContext("health_strategy", logs.MakeSink());

        strategy::Runner runner(data, venue, std::move(strat_owner), opts,
                                clock);
        ASSERT_OK(runner.Begin());

        data->EmitQuote(MakeQuote(kBtc, AtSec(80'000), AtSec(80'100)));
        EXPECT_TRUE(runner.Drain());
        data->EmitQuote(MakeQuote(kBtc, AtSec(80'200), AtSec(80'101)));
        EXPECT_TRUE(runner.Drain());
        runner.End();

        EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);
    }

    // 2. Run() with clock_skew_warning = 0 disables warnings completely.
    {
        LogCollector logs;
        LoopGate gate;
        std::atomic<std::int64_t> now_sec{85'000};
        auto clock = [&] { return AtSec(now_sec.load()); };

        auto data = std::make_shared<HealthDataSource>();
        auto venue = std::make_shared<HealthVenue>();
        auto strat_owner = std::make_unique<HealthStrategy>();
        strat_owner->gate = &gate;
        strat_owner->needs.symbols = {kBtc};
        strat_owner->needs.quotes = true;

        strategy::RunnerOptions opts;
        opts.fill_poll_interval = 0ms;
        opts.holdings_check_interval = 0ms;
        opts.stale_quote_warning = 0ms;
        opts.quote_stream_down = 0ms;
        opts.clock_skew_warning = 0ms;
        opts.log = LogContext("health_strategy", logs.MakeSink());

        strategy::Runner runner(data, venue, std::move(strat_owner), opts,
                                clock);
        runner.SetLoopCallback(gate.Callback(), 30s);
        std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
        ASSERT_TRUE(gate.WaitForTurn(1));

        data->EmitQuote(MakeQuote(kBtc, AtSec(85'000), AtSec(85'060)));
        ASSERT_TRUE(gate.WaitForHandled(1));
        now_sec.store(85'120);
        data->EmitQuote(MakeQuote(kBtc, AtSec(85'120), AtSec(85'061)));
        ASSERT_TRUE(gate.WaitForHandled(2));

        runner.Stop();
        run_thread.join();
        EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);
    }

    // 3. With clock_skew_warning on, conflated quotes use wire receipt time
    // rather than delayed drain time.
    {
        LogCollector logs;
        LoopGate gate;
        std::atomic<std::int64_t> now_sec{90'000};
        auto clock = [&] { return AtSec(now_sec.load()); };

        auto data = std::make_shared<HealthDataSource>();
        auto venue = std::make_shared<HealthVenue>();

        std::mutex block_mutex;
        std::condition_variable block_cv;
        bool in_first_quote = false;
        bool release_first_quote = false;

        auto strat_owner = std::make_unique<HealthStrategy>();
        strat_owner->gate = &gate;
        strat_owner->needs.symbols = {kBtc};
        strat_owner->needs.quotes = true;
        strat_owner->on_quote = [&](strategy::Context&, const types::Quote&) {
            std::unique_lock lock(block_mutex);
            if (!in_first_quote) {
                in_first_quote = true;
                block_cv.notify_all();
                block_cv.wait(lock, [&] { return release_first_quote; });
            }
        };

        strategy::RunnerOptions opts;
        opts.fill_poll_interval = 0ms;
        opts.holdings_check_interval = 0ms;
        opts.stale_quote_warning = 0ms;
        opts.quote_stream_down = 0ms;
        opts.clock_skew_warning = 5s;
        opts.log = LogContext("health_strategy", logs.MakeSink());

        strategy::Runner runner(data, venue, std::move(strat_owner), opts,
                                clock);
        runner.SetLoopCallback(gate.Callback(), 30s);

        std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
        ASSERT_TRUE(gate.WaitForTurn(1));

        // First quote establishes baseline and blocks inside OnQuote.
        data->EmitQuote(MakeQuote(kBtc, AtSec(90'000), AtSec(90'000)));
        {
            std::unique_lock lock(block_mutex);
            ASSERT_TRUE(
                block_cv.wait_for(lock, 5s, [&] { return in_first_quote; }));
        }

        // While OnQuote is blocked, a healthy trade quote arrives at 90'001
        // (0 s skew), followed 9 s later by a book-only quote carrying forward
        // the 90'001 exchange_time at received=90'010, and OnQuote unblocks at
        // 90'012. Wire receipt of the 90'001 timestamp was 90'001 -> no skew!
        now_sec.store(90'001);
        data->EmitQuote(MakeQuote(kBtc, AtSec(90'001), AtSec(90'001), "101"));
        now_sec.store(90'010);
        data->EmitQuote(MakeQuote(kBtc, AtSec(90'010), AtSec(90'001), "102"));
        now_sec.store(90'012);
        {
            std::lock_guard lock(block_mutex);
            release_first_quote = true;
        }
        block_cv.notify_all();

        ASSERT_TRUE(gate.WaitForHandled(2));
        EXPECT_EQ(runner.ConflatedQuotes(), 1u);
        EXPECT_EQ(logs.Count(LogContext::Level::kWarn, "clock skew"), 0u);

        runner.Stop();
        run_thread.join();
    }
}

class TimedFakeVenue final : public kestrel::testing::RecordingVenue {
   public:
    TimedFakeVenue(std::string name,
                   std::atomic<std::int64_t>& steady_us_ref)
        : RecordingVenue(std::move(name)), mSteadyUs(steady_us_ref) {}

    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override {
        mSteadyUs.fetch_add(place_elapsed_us);
        if (wall_ms) {
            wall_ms->fetch_add(place_wall_delta_ms);
        }
        return RecordingVenue::PlaceOrder(request);
    }

    types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& request) override {
        mSteadyUs.fetch_add(oco_elapsed_us);
        return RecordingVenue::PlaceOco(request);
    }

    types::Result<trading::CancelOutcome> CancelOrder(
        const std::string& order_id) override {
        mSteadyUs.fetch_add(cancel_elapsed_us);
        return RecordingVenue::CancelOrder(order_id);
    }

    types::Result<std::vector<std::string>> CancelAll() override {
        mSteadyUs.fetch_add(cancel_all_elapsed_us);
        return RecordingVenue::CancelAll();
    }

    types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
        trading::ExecutionCallback callback) override {
        if (!pushes) {
            return RecordingVenue::StreamExecutions(std::move(callback));
        }
        {
            std::lock_guard lock(mPushMutex);
            pushed = std::move(callback);
        }
        if (pushes_live_on_subscribe) {
            Emit(trading::ExecutionUpdate{.live = true});
        }
        return std::make_unique<FakeHealthSubscription>(exec_stream);
    }

    void Emit(const trading::ExecutionUpdate& update) {
        trading::ExecutionCallback cb;
        {
            std::lock_guard lock(mPushMutex);
            cb = pushed;
        }
        if (cb) {
            cb(update);
        }
    }

    std::int64_t place_elapsed_us = 130'000;
    std::int64_t place_wall_delta_ms = 0;
    std::atomic<std::int64_t>* wall_ms = nullptr;
    std::int64_t oco_elapsed_us = 210'000;
    std::int64_t cancel_elapsed_us = 95'000;
    std::int64_t cancel_all_elapsed_us = 150'000;
    std::shared_ptr<StreamState> exec_stream = std::make_shared<StreamState>();

   private:
    std::atomic<std::int64_t>& mSteadyUs;
    std::mutex mPushMutex;
};

const types::OrderLatency* FindOrderMetric(
    const std::vector<types::OrderLatency>& rows, std::string_view metric) {
    const auto it =
        std::ranges::find(rows, metric, &types::OrderLatency::metric);
    return it == rows.end() ? nullptr : &*it;
}

TEST(RunnerHealthTest,
     RecordsOrderSideLatencyWindowsAndSummaryAcrossLiveOperations) {
    LogCollector logs;
    LoopGate gate;
    std::atomic<std::int64_t> now_ms{100'000'000};
    std::atomic<std::int64_t> steady_us{1'000'000};
    auto clock = [&] { return types::FromEpochMillis(now_ms.load()); };
    auto steady_clock = [&] {
        return std::chrono::steady_clock::time_point(
            std::chrono::microseconds(steady_us.load()));
    };

    auto data = std::make_shared<HealthDataSource>();
    auto venue = std::make_shared<TimedFakeVenue>("binanceus", steady_us);
    venue->oco = true;
    venue->pushes = true;
    venue->shared_account_fills = true;
    venue->client_id_prefix = "kst-9-";
    venue->cancel_result = trading::CancelOutcome::kCancelled;

    auto trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
    auto strat_owner = std::make_unique<HealthStrategy>();
    strat_owner->gate = &gate;
    strat_owner->needs.symbols = {kBtc};
    strat_owner->needs.quotes = true;

    int quote_step = 0;
    strat_owner->on_quote = [&](strategy::Context& ctx, const types::Quote&) {
        ++quote_step;
        if (quote_step == 1) {
            // 1. PlaceOrder succeeds (130 ms) with ack server timestamp 40 ms
            // behind local clock (-40 ms clock_skew).
            venue->ack_override = types::OrderAcknowledgement{
                "order-1", "kst-9-1", types::OrderState::kNew,
                types::FromEpochMillis(now_ms.load() - 40)};
            types::OrderRequest ok_req;
            ok_req.symbol = kBtc;
            ok_req.side = types::Side::kBuy;
            ok_req.type = types::OrderType::kLimit;
            ok_req.quantity = D("0.1");
            ok_req.limit_price = D("100");
            ok_req.client_order_id = "kst-9-1";
            ASSERT_OK(ctx.Venue().PlaceOrder(ok_req));
            venue->ack_override.reset();

            // 2. Local risk-gate refusal (notional > 50) never reaches the
            // venue and must NOT be counted in order_ack!
            types::OrderRequest gated_req = ok_req;
            gated_req.quantity = D("1");  // 1 * 100 = 100 > max_order_notional
            gated_req.client_order_id = "kst-9-gated";
            ASSERT_FALSE(ctx.Venue().PlaceOrder(gated_req));

            // 3. Venue PlaceOco failure (210 ms) counts in order_ack errors.
            venue->oco_error = ErrorCategory::kServer;
            types::OcoRequest oco_req{kBtc, types::Side::kSell, D("0.1"),
                                      D("110"), D("95")};
            ASSERT_FALSE(ctx.Venue().PlaceOco(oco_req));
            venue->oco_error.reset();

            // 4. CancelOrder succeeds (95 ms) and CancelOrder error (95 ms).
            ASSERT_OK(ctx.Venue().CancelOrder("order-1"));
            venue->cancel_error = ErrorCategory::kNetwork;
            ASSERT_FALSE(ctx.Venue().CancelOrder("order-1"));
            venue->cancel_error.reset();
        }
    };

    trading::RiskLimits risk;
    risk.max_order_notional = D("50");
    strategy::RunnerOptions opts;
    opts.risk = risk;
    opts.trade_log = trade_log;
    opts.pnl_interval = 0ms;
    opts.latency_interval = 60s;
    opts.fill_poll_interval = 0ms;
    opts.fill_backstop_interval = 0ms;
    opts.holdings_check_interval = 0ms;
    opts.stale_quote_warning = 0ms;
    opts.quote_stream_down = 0ms;
    opts.clock_skew_warning = 0ms;  // warnings off; skew metrics still recorded
    opts.steady_clock = steady_clock;
    opts.log = LogContext("health_strategy", logs.MakeSink());

    strategy::Runner runner(data, venue, std::move(strat_owner), opts, clock);
    runner.SetLoopCallback(gate.Callback(), 30s);

    std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
    ASSERT_TRUE(gate.WaitForTurn(1));

    // Initial resting snapshot (rx=100'000.000s, exch=99'995.000s) is NOT
    // recorded as clock_skew; trigger quote_step == 1 placements/cancels.
    data->EmitQuote(MakeQuote(kBtc, types::FromEpochMillis(100'000'000),
                              types::FromEpochMillis(99'995'000)));
    ASSERT_TRUE(gate.WaitForHandled(1));

    // Strictly advancing live quote (+25 ms venue ahead of local).
    now_ms.store(100'001'000);
    data->EmitQuote(MakeQuote(kBtc, types::FromEpochMillis(100'001'000),
                              types::FromEpochMillis(100'001'025)));
    ASSERT_TRUE(gate.WaitForHandled(2));

    // Pushed OrderStatus update for tracked order-1 (-15 ms venue behind) does
    // NOT record fill_visibility, and records clock_skew.
    types::OrderStatus pushed_cancel;
    pushed_cancel.order_id = "order-1";
    pushed_cancel.client_order_id = "kst-9-1";
    pushed_cancel.symbol = kBtc;
    pushed_cancel.side = types::Side::kBuy;
    pushed_cancel.type = types::OrderType::kLimit;
    pushed_cancel.quantity = D("0.1");
    pushed_cancel.state = types::OrderState::kCancelled;
    pushed_cancel.updated_time = types::FromEpochMillis(100'000'985);
    venue->Emit(trading::ExecutionUpdate{.order = pushed_cancel});
    ASSERT_TRUE(gate.WaitForHandled(3));

    // Pushed owned fill records clock_skew (-10 ms), NOT fill_visibility.
    types::Fill pushed_fill;
    pushed_fill.fill_id = "pushed-f1";
    pushed_fill.order_id = "order-1";
    pushed_fill.client_order_id = "kst-9-1";
    pushed_fill.symbol = kBtc;
    pushed_fill.side = types::Side::kBuy;
    pushed_fill.quantity = D("0.05");
    pushed_fill.price = D("100");
    pushed_fill.fee = D("0");
    pushed_fill.fee_asset = "USD";
    pushed_fill.time = types::FromEpochMillis(100'000'990);
    venue->Emit(trading::ExecutionUpdate{.fill = pushed_fill});
    ASSERT_TRUE(gate.WaitForHandled(4));

    // Advance 61 s to flush the first order_latency window into trade_log.
    now_ms.store(100'061'000);
    data->EmitQuote(MakeQuote(kBtc, types::FromEpochMillis(100'061'000),
                              types::FromEpochMillis(100'061'000)));
    ASSERT_TRUE(gate.WaitForHandled(5));

    // Trigger GetFills catch-up with:
    // - pushed_fill already delivered over WS (must NOT record 60 s visibility)
    // - foreign fill (must be ignored)
    // - owned fill-a (fill.time 180 ms before poll -> +180 ms)
    // - owned fill-b (venue clock 12 ms ahead of poll -> signed -12 ms)
    types::Fill foreign = pushed_fill;
    foreign.fill_id = "foreign-f";
    foreign.order_id = "foreign-99";
    foreign.client_order_id = "manual-1";
    foreign.time = types::FromEpochMillis(100'061'500);

    types::Fill polled_a = pushed_fill;
    polled_a.fill_id = "polled-a";
    polled_a.time = types::FromEpochMillis(100'061'820);

    types::Fill polled_b = pushed_fill;
    polled_b.fill_id = "polled-b";
    polled_b.time = types::FromEpochMillis(100'062'012);

    venue->fills = {pushed_fill, foreign, polled_a, polled_b};
    now_ms.store(100'062'000);
    // Stop() runs End() -> PollFills() -> Finish() (flushes second window); a
    // second poll seeing polled_a/polled_b at the cursor would be deduplicated.
    runner.Stop();
    run_thread.join();

    const auto summary = runner.OrderLatencySummary();
    const auto* ack = FindOrderMetric(summary, "order_ack");
    ASSERT_NE(ack, nullptr);
    EXPECT_EQ(ack->count, 2u);   // startup none; risk refusal excluded
    EXPECT_EQ(ack->errors, 1u);  // PlaceOco kServer
    EXPECT_DOUBLE_EQ(ack->min_ms, 130.0);
    EXPECT_DOUBLE_EQ(ack->max_ms, 210.0);

    const auto* cancel = FindOrderMetric(summary, "cancel_ack");
    ASSERT_NE(cancel, nullptr);
    EXPECT_EQ(cancel->count, 2u);  // startup CancelAll excluded by Begin()
    EXPECT_EQ(cancel->errors, 1u);
    EXPECT_DOUBLE_EQ(cancel->min_ms, 95.0);
    EXPECT_DOUBLE_EQ(cancel->max_ms, 95.0);

    const auto* vis = FindOrderMetric(summary, "fill_visibility");
    ASSERT_NE(vis, nullptr);
    EXPECT_EQ(vis->count, 2u);  // only polled_a and polled_b
    EXPECT_EQ(vis->errors, 0u);
    EXPECT_DOUBLE_EQ(vis->min_ms, -12.0);
    EXPECT_DOUBLE_EQ(vis->max_ms, 180.0);

    const auto* skew = FindOrderMetric(summary, "clock_skew");
    ASSERT_NE(skew, nullptr);
    // Samples: ack (-40), quote2 (+25), pushed_cancel (-15), pushed_fill (-10),
    // quote3 (0). Initial resting quote1 (-5000) was excluded.
    EXPECT_EQ(skew->count, 5u);
    EXPECT_EQ(skew->errors, 0u);
    EXPECT_DOUBLE_EQ(skew->min_ms, -40.0);
    EXPECT_DOUBLE_EQ(skew->max_ms, 25.0);

    ASSERT_EQ(trade_log->order_latency.size(), 2u);
    EXPECT_NE(
        FindOrderMetric(trade_log->order_latency[0].rows, "order_ack"),
        nullptr);
    EXPECT_NE(
        FindOrderMetric(trade_log->order_latency[1].rows, "fill_visibility"),
        nullptr);
}

TEST(RunnerHealthTest,
     SkipsOrderLatencyOnPaperVenueAndDeduplicatesRepeatedFillPolls) {
    // 1. PaperTradingVenue records zero order_latency metrics even in Run().
    {
        LoopGate gate;
        std::atomic<std::int64_t> now_sec{70'000};
        auto clock = [&] { return AtSec(now_sec.load()); };
        auto data = std::make_shared<HealthDataSource>();
        trading::PaperOptions paper_opts;
        paper_opts.initial_balances = {{"USD", D("10000")}};
        auto paper = std::make_shared<trading::PaperTradingVenue>(
            data, paper_opts, clock);
        auto trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();

        auto strat = std::make_unique<HealthStrategy>();
        strat->gate = &gate;
        strat->needs.symbols = {kBtc};
        strat->needs.quotes = true;
        bool ordered = false;
        strat->on_quote = [&](strategy::Context& ctx, const types::Quote&) {
            if (!ordered) {
                ordered = true;
                types::OrderRequest req;
                req.symbol = kBtc;
                req.side = types::Side::kBuy;
                req.type = types::OrderType::kMarket;
                req.quantity = D("0.1");
                ASSERT_OK(ctx.Venue().PlaceOrder(req));
            }
        };

        strategy::RunnerOptions opts;
        opts.trade_log = trade_log;
        opts.latency_interval = 60s;
        opts.fill_poll_interval = 0ms;
        opts.holdings_check_interval = 0ms;
        strategy::Runner runner(data, paper, std::move(strat), opts, clock);
        runner.SetLoopCallback(gate.Callback(), 30s);

        std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
        ASSERT_TRUE(gate.WaitForTurn(1));
        data->EmitQuote(MakeQuote(kBtc, AtSec(70'000), AtSec(70'002)));
        ASSERT_TRUE(gate.WaitForHandled(1));
        runner.Stop();
        run_thread.join();

        EXPECT_TRUE(runner.OrderLatencySummary().empty());
        EXPECT_TRUE(trade_log->order_latency.empty());
    }

    // 1b. Pre-wrapped RiskGatedVenue(PaperTradingVenue) with options.risk
    // unset also records zero order_latency metrics.
    {
        LoopGate gate;
        std::atomic<std::int64_t> now_sec{75'000};
        auto clock = [&] { return AtSec(now_sec.load()); };
        auto data = std::make_shared<HealthDataSource>();
        trading::PaperOptions paper_opts;
        paper_opts.initial_balances = {{"USD", D("10000")}};
        auto paper = std::make_shared<trading::PaperTradingVenue>(
            data, paper_opts, clock);
        trading::RiskLimits limits;
        limits.max_order_notional = D("1000");
        auto gated_paper = std::make_shared<trading::RiskGatedVenue>(
            paper, limits, clock, data->Hours());
        auto trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();

        auto strat = std::make_unique<HealthStrategy>();
        strat->gate = &gate;
        strat->needs.symbols = {kBtc};
        strat->needs.quotes = true;
        bool ordered = false;
        strat->on_quote = [&](strategy::Context& ctx, const types::Quote&) {
            if (!ordered) {
                ordered = true;
                types::OrderRequest req;
                req.symbol = kBtc;
                req.side = types::Side::kBuy;
                req.type = types::OrderType::kMarket;
                req.quantity = D("0.1");
                ASSERT_OK(ctx.Venue().PlaceOrder(req));
            }
        };

        strategy::RunnerOptions opts;
        opts.trade_log = trade_log;
        opts.latency_interval = 60s;
        opts.fill_poll_interval = 0ms;
        opts.holdings_check_interval = 0ms;
        strategy::Runner runner(data, gated_paper, std::move(strat), opts,
                                clock);
        runner.SetLoopCallback(gate.Callback(), 30s);

        std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
        ASSERT_TRUE(gate.WaitForTurn(1));
        const auto q = MakeQuote(kBtc, AtSec(75'000), AtSec(75'002));
        paper->OnQuote(q);
        data->EmitQuote(q);
        ASSERT_TRUE(gate.WaitForHandled(1));
        runner.Stop();
        run_thread.join();

        EXPECT_TRUE(runner.OrderLatencySummary().empty());
        EXPECT_TRUE(trade_log->order_latency.empty());
    }

    // 2. Schwab/Kraken local-clock OrderAcknowledgement::time is not treated as
    // venue clock_skew, repeated GetFills polls do not recount the cursor fill,
    // and historical pre-run fills are skipped.
    {
        std::atomic<std::int64_t> now_ms{200'000'000};
        std::atomic<std::int64_t> steady_us{5'000'000};
        auto clock = [&] { return types::FromEpochMillis(now_ms.load()); };
        auto steady_clock = [&] {
            return std::chrono::steady_clock::time_point(
                std::chrono::microseconds(steady_us.load()));
        };

        auto data = std::make_shared<HealthDataSource>();
        auto venue = std::make_shared<TimedFakeVenue>("schwab", steady_us);
        venue->ack_override = types::OrderAcknowledgement{
            "ord-1", "", types::OrderState::kNew,
            types::FromEpochMillis(199'999'800)};

        auto strat = std::make_unique<HealthStrategy>();
        strat->needs.symbols = {kBtc};
        strat->needs.quotes = true;
        strat->on_start = [](strategy::Context& ctx) {
            types::OrderStatus adopted;
            adopted.order_id = "ord-pre-run";
            adopted.symbol = kBtc;
            adopted.side = types::Side::kBuy;
            adopted.type = types::OrderType::kLimit;
            adopted.state = types::OrderState::kNew;
            adopted.quantity = D("0.1");
            adopted.limit_price = D("99");
            adopted.created_time = types::FromEpochMillis(199'400'000);
            ctx.TrackOrder(adopted);

            types::OrderRequest req;
            req.symbol = kBtc;
            req.side = types::Side::kBuy;
            req.type = types::OrderType::kLimit;
            req.quantity = D("0.1");
            req.limit_price = D("100");
            ASSERT_OK(ctx.Venue().PlaceOrder(req));
        };

        strategy::RunnerOptions opts;
        opts.steady_clock = steady_clock;
        strategy::Runner runner(data, venue, std::move(strat), opts, clock);
        ASSERT_OK(runner.Begin());

        types::Fill historical;
        historical.fill_id = "f-historical";
        historical.order_id = "ord-pre-run";
        historical.symbol = kBtc;
        historical.side = types::Side::kBuy;
        historical.quantity = D("0.1");
        historical.price = D("99");
        historical.fee = D("0");
        historical.fee_asset = "USD";
        historical.time = types::FromEpochMillis(199'500'000);

        types::Fill owned;
        owned.fill_id = "f-1";
        owned.order_id = "ord-1";
        owned.symbol = kBtc;
        owned.side = types::Side::kBuy;
        owned.quantity = D("0.1");
        owned.price = D("100");
        owned.fee = D("0");
        owned.fee_asset = "USD";
        owned.time = types::FromEpochMillis(200'000'000);
        venue->fills = {historical, owned};

        now_ms.store(200'000'250);
        EXPECT_TRUE(runner.Drain());  // historical skipped; f-1 is +250 ms
        now_ms.store(200'005'000);
        EXPECT_TRUE(runner.Drain());  // second poll sees f-1 at cursor -> skip
        runner.End();

        const auto summary = runner.OrderLatencySummary();
        EXPECT_EQ(FindOrderMetric(summary, "clock_skew"), nullptr);
        const auto* vis = FindOrderMetric(summary, "fill_visibility");
        ASSERT_NE(vis, nullptr);
        EXPECT_EQ(vis->count, 1u);
        EXPECT_DOUBLE_EQ(vis->p50_ms, 250.0);
    }
}

TEST(RunnerHealthTest,
     OrderLatencyFiltersSlowRecoveryReconnectSnapshotsAndLocalErrors) {
    LoopGate gate;
    std::atomic<std::int64_t> now_ms{300'000'000};
    std::atomic<std::int64_t> steady_us{10'000'000};
    auto clock = [&] { return types::FromEpochMillis(now_ms.load()); };
    auto steady_clock = [&] {
        return std::chrono::steady_clock::time_point(
            std::chrono::microseconds(steady_us.load()));
    };

    auto data = std::make_shared<HealthDataSource>();
    auto venue = std::make_shared<TimedFakeVenue>("binanceus", steady_us);
    venue->wall_ms = &now_ms;
    venue->oco = false;  // PlaceOco returns local kNotImplemented
    venue->pushes = true;
    venue->cancel_result = trading::CancelOutcome::kCancelled;

    auto strat = std::make_unique<HealthStrategy>();
    strat->gate = &gate;
    strat->needs.symbols = {kBtc};
    strat->needs.quotes = true;
    int step = 0;
    strat->on_quote = [&](strategy::Context& ctx, const types::Quote&) {
        ++step;
        if (step == 1) {
            // 1. Fast direct PlaceOrder (100 ms RTT: wall 300'000'000 ->
            // 300'000'100, midpoint 300'000'050; ack=300'000'030 -> -20 ms).
            venue->place_elapsed_us = 100'000;
            venue->place_wall_delta_ms = 100;
            venue->ack_override = types::OrderAcknowledgement{
                "ord-fast", "kst-fast", types::OrderState::kNew,
                types::FromEpochMillis(300'000'030)};
            types::OrderRequest req;
            req.symbol = kBtc;
            req.side = types::Side::kBuy;
            req.type = types::OrderType::kLimit;
            req.quantity = D("0.1");
            req.limit_price = D("100");
            ASSERT_OK(ctx.Venue().PlaceOrder(req));

            // 2. Slow timeout-recovered PlaceOrder (3.5 s > 2 s) with stale
            // placement ack->time: counts in order_ack (3500 ms), NOT
            // clock_skew!
            venue->place_elapsed_us = 3'500'000;
            venue->place_wall_delta_ms = 3'500;
            venue->ack_override = types::OrderAcknowledgement{
                "ord-slow", "kst-slow", types::OrderState::kNew,
                types::FromEpochMillis(300'000'150)};
            ASSERT_OK(ctx.Venue().PlaceOrder(req));
            venue->ack_override.reset();
            venue->place_wall_delta_ms = 0;

            // 3. Local pre-send / unsupported errors (kNotImplemented on
            // PlaceOco, kInvalidArgument / kUnsupported on PlaceOrder, and
            // kInvalidArgument on CancelOrder) do NOT add order_ack /
            // cancel_ack samples or errors!
            venue->oco_elapsed_us = 0;
            types::OcoRequest oco_req{kBtc, types::Side::kSell, D("0.1"),
                                      D("110"), D("95")};
            ASSERT_FALSE(ctx.Venue().PlaceOco(oco_req));

            venue->place_elapsed_us = 0;
            venue->place_error =
                types::MakeError(ErrorCategory::kInvalidArgument, "bad")
                    .error();
            ASSERT_FALSE(ctx.Venue().PlaceOrder(req));
            venue->place_error =
                types::MakeError(ErrorCategory::kUnsupported, "unsupported")
                    .error();
            ASSERT_FALSE(ctx.Venue().PlaceOrder(req));
            venue->place_error.reset();

            venue->cancel_elapsed_us = 0;
            venue->cancel_error = ErrorCategory::kInvalidArgument;
            ASSERT_FALSE(ctx.Venue().CancelOrder(""));
            venue->cancel_error.reset();
        }
    };

    strategy::RunnerOptions opts;
    opts.fill_poll_interval = 0ms;
    opts.fill_backstop_interval = 0ms;
    opts.missing_order_polls = 100;
    opts.holdings_check_interval = 0ms;
    opts.stale_quote_warning = 0ms;
    opts.quote_stream_down = 0ms;
    opts.clock_skew_warning = 0ms;
    opts.steady_clock = steady_clock;

    strategy::Runner runner(data, venue, std::move(strat), opts, clock);
    runner.SetLoopCallback(gate.Callback(), 30s);

    std::thread run_thread([&] { ASSERT_OK(runner.Run()); });
    ASSERT_TRUE(gate.WaitForTurn(1));

    // Initial resting quote does not sample clock_skew; runs step == 1.
    data->EmitQuote(MakeQuote(kBtc, types::FromEpochMillis(300'000'000),
                              types::FromEpochMillis(299'995'000)));
    ASSERT_TRUE(gate.WaitForHandled(1));

    // Simulate execution stream disconnect at t=300'004'000 -> order update
    // while down -> reconnect at t=300'010'000 -> stale reconnect snapshot and
    // stale mid-outage terminal update.
    now_ms.store(300'004'000);
    venue->Emit(trading::ExecutionUpdate{.live = false});

    types::OrderStatus while_down;
    while_down.order_id = "ord-fast";
    while_down.symbol = kBtc;
    while_down.side = types::Side::kBuy;
    while_down.type = types::OrderType::kLimit;
    while_down.quantity = D("0.1");
    while_down.filled_quantity = D("0.02");
    while_down.state = types::OrderState::kPartiallyFilled;
    while_down.created_time = types::FromEpochMillis(300'000'030);
    while_down.updated_time = types::FromEpochMillis(300'003'900);
    venue->Emit(trading::ExecutionUpdate{.order = while_down});
    ASSERT_TRUE(gate.WaitForHandled(2));

    now_ms.store(300'010'000);
    venue->Emit(trading::ExecutionUpdate{.live = true});

    // Reconnect active snapshot with older partial fill timestamp -> skipped!
    types::OrderStatus snap_active = while_down;
    snap_active.filled_quantity = D("0.05");
    snap_active.updated_time = types::FromEpochMillis(300'003'950);
    venue->Emit(trading::ExecutionUpdate{.order = snap_active});
    ASSERT_TRUE(gate.WaitForHandled(3));

    // Delayed terminal update from during the outage (updated_time > created,
    // <= last_stream_live) -> skipped!
    types::OrderStatus stale_term = while_down;
    stale_term.order_id = "ord-slow";
    stale_term.filled_quantity = D("0");
    stale_term.state = types::OrderState::kCancelled;
    stale_term.created_time = types::FromEpochMillis(300'000'150);
    stale_term.updated_time = types::FromEpochMillis(300'006'000);
    venue->Emit(trading::ExecutionUpdate{.order = stale_term});
    ASSERT_TRUE(gate.WaitForHandled(4));

    // Fresh live cancel AFTER reconnect (t=300'012'000, updated=300'012'015 ->
    // +15 ms clock_skew) IS sampled!
    now_ms.store(300'012'000);
    types::OrderStatus fresh_term = while_down;
    fresh_term.order_id = "ord-fast";
    fresh_term.state = types::OrderState::kCancelled;
    fresh_term.updated_time = types::FromEpochMillis(300'012'015);
    venue->Emit(trading::ExecutionUpdate{.order = fresh_term});
    ASSERT_TRUE(gate.WaitForHandled(5));

    runner.Stop();
    run_thread.join();

    const auto summary = runner.OrderLatencySummary();
    const auto* ack = FindOrderMetric(summary, "order_ack");
    ASSERT_NE(ack, nullptr);
    EXPECT_EQ(ack->count, 2u);   // only ord-fast (100 ms) and ord-slow (3500)
    EXPECT_EQ(ack->errors, 0u);  // local errors excluded
    EXPECT_DOUBLE_EQ(ack->min_ms, 100.0);
    EXPECT_DOUBLE_EQ(ack->max_ms, 3500.0);

    // Local CancelOrder("") kInvalidArgument excluded -> no cancel_ack rows!
    EXPECT_EQ(FindOrderMetric(summary, "cancel_ack"), nullptr);

    const auto* skew = FindOrderMetric(summary, "clock_skew");
    ASSERT_NE(skew, nullptr);
    // Only 2 samples: ord-fast midpoint ack (-20 ms) and post-reconnect
    // fresh_term (+15 ms). Slow recovery, while_down, snap_active, and
    // stale_term were all excluded!
    EXPECT_EQ(skew->count, 2u);
    EXPECT_DOUBLE_EQ(skew->min_ms, -20.0);
    EXPECT_DOUBLE_EQ(skew->max_ms, 15.0);
}

}  // namespace
