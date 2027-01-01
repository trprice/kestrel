// A paper account that outlives its process ([paper] account): the paper
// venue's save and restore, and a run killed and taken up again with the real
// runner, risk gate and breakout strategy. What survives a kill is what was
// written to `Disk`, so a kill is simulated by letting no later write reach
// it. PaperAccountStoreTest runs only when KESTREL_TEST_DBNAME is set.

#include "kestrel/trading/paper_account.hpp"

#include <gtest/gtest.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "db_fixture.hpp"
#include "error_lines.hpp"
#include "kestrel/config/configuration.hpp"
#include "kestrel/db/paper_account_store.hpp"
#include "kestrel/db/trade_store.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/strategy/breakout.hpp"
#include "kestrel/strategy/runner.hpp"
#include "kestrel/trading/paper_trading_venue.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using trading::PaperAccountState;
using trading::PaperTradingVenue;
using types::Decimal;
using types::ErrorCategory;
using types::OrderType;
using types::Side;
using types::Timeframe;

constexpr const char* kSymbol = "BTC/USD";

template <typename T>
void ExpectOk(const types::Result<T>& result) {
    EXPECT_TRUE(result.has_value()) << result.error().ToString();
}

types::Timestamp Hour(int h, int minute = 0) {
    return types::FromEpochSeconds(std::int64_t{h} * 3600 +
                                   std::int64_t{minute} * 60);
}

// Everything a killed run leaves behind.
struct Disk {
    std::optional<std::string> account;  // as JSON, as the database has it
    std::map<std::string, std::string> state;
    std::vector<types::Fill> fills;
    int writes = 0;
    // The process is dead after this many writes: later ones are lost.
    std::optional<int> die_after;

    bool Dead() const { return die_after && writes >= *die_after; }
    PaperAccountState Account() const {
        auto parsed = db::PaperAccountFromJson(account.value());
        EXPECT_TRUE(parsed.has_value());
        return parsed.value_or(PaperAccountState{});
    }
};

class DiskAccount : public trading::PaperAccountStore {
   public:
    explicit DiskAccount(std::shared_ptr<Disk> disk) : mDisk(std::move(disk)) {}
    types::Result<void> Save(const PaperAccountState& state,
                             std::span<const NewFill> fills) override {
        ++saves;
        if (fail) {
            return types::MakeError(ErrorCategory::kNetwork, "down");
        }
        if (mDisk->Dead()) {
            return {};
        }
        ++mDisk->writes;
        mDisk->account = db::PaperAccountToJson(state);
        for (const auto& fill : fills) {
            mDisk->fills.push_back(fill.fill);
        }
        return {};
    }
    types::Result<void> Keep() override {
        ++keeps;
        if (fail) {
            return types::MakeError(ErrorCategory::kNetwork, "down");
        }
        lost = lost || taken;
        return {};
    }
    bool Lost() const override { return lost; }

    int saves = 0;
    int keeps = 0;
    bool taken = false;  // by another process, which Keep finds out
    bool fail = false;
    bool lost = false;

   private:
    std::shared_ptr<Disk> mDisk;
};

class DiskState : public strategy::StateStore {
   public:
    explicit DiskState(std::shared_ptr<Disk> disk) : mDisk(std::move(disk)) {}
    types::Result<std::optional<std::string>> Load(
        const std::string& key) override {
        const auto it = mDisk->state.find(key);
        return it == mDisk->state.end() ? std::optional<std::string>()
                                        : std::optional(it->second);
    }
    types::Result<void> Save(const std::string& key,
                             const std::string& value) override {
        if (!mDisk->Dead()) {
            ++mDisk->writes;
            mDisk->state[key] = value;
        }
        return {};
    }
    types::Result<void> Erase(const std::string& key) override {
        mDisk->state.erase(key);
        return {};
    }

   private:
    std::shared_ptr<Disk> mDisk;
};

// Hourly bars up to the test's clock, and quotes the test sends.
class Market : public data::DataSource {
   public:
    class Sub : public data::Subscription {
       public:
        void Stop() override {}
    };
    std::string_view Name() const override { return "market"; }
    types::Result<std::vector<types::Bar>> GetBars(
        const types::Symbol&, Timeframe, types::Timestamp start,
        types::Timestamp end) override {
        std::vector<types::Bar> out;
        for (const auto& bar : bars) {
            if (bar.open_time >= start && bar.open_time < end &&
                bar.open_time + std::chrono::hours(1) <= now) {
                out.push_back(bar);
            }
        }
        return out;
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamQuotes(
        const std::vector<std::string>&, data::QuoteCallback cb) override {
        if (first_quote) {
            cb(*first_quote);
        }
        quote_callbacks.push_back(std::move(cb));
        return std::unique_ptr<data::Subscription>(new Sub);
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamBars(
        const std::vector<std::string>&, Timeframe,
        data::BarCallback cb) override {
        bar_callback = std::move(cb);
        return std::unique_ptr<data::Subscription>(new Sub);
    }
    types::Result<types::SymbolInfo> GetSymbolInfo(
        const types::Symbol&) override {
        return types::SymbolInfo{
            kSymbol, D("0.01"), D("0.0001"), D("0.0001"), {}};
    }

    std::shared_ptr<const types::MarketHours> Hours() const override {
        return hours;
    }

    types::Quote Quote(const char* bid, const char* ask) const {
        types::Quote quote;
        quote.symbol = kSymbol;
        quote.venue = "market";
        quote.received_time = now;
        quote.bid = D(bid);
        quote.ask = D(ask);
        return quote;
    }

    std::vector<types::Bar> bars;
    types::Timestamp now;
    std::optional<types::Quote> first_quote;  // on subscribing
    std::shared_ptr<const types::MarketHours> hours =
        types::MarketHours::AlwaysOpen();
    std::vector<data::QuoteCallback> quote_callbacks;
    data::BarCallback bar_callback;
};

// A run on the account on `disk`, driven a step at a time.
class Session {
   public:
    struct Setup {
        strategy::BreakoutParams params;
        trading::PaperOptions paper;
        std::optional<trading::RiskLimits> risk;
        std::shared_ptr<kestrel::testing::FakeTradeLog> log;
    };

    Session(const std::shared_ptr<Disk>& disk, std::shared_ptr<Market> market,
            const Setup& setup)
        : mMarket(std::move(market)) {
        mMarket->quote_callbacks.clear();
        const auto clock = [market = mMarket] { return market->now; };
        venue =
            std::make_shared<PaperTradingVenue>(mMarket, setup.paper, clock);
        std::optional<PaperAccountState> resumed;
        if (disk->account) {
            resumed = disk->Account();
        }
        account = std::make_shared<DiskAccount>(disk);
        ExpectOk(venue->UseAccount(account, resumed ? &*resumed : nullptr));
        ExpectOk(venue->Start({kSymbol}));
        strategy::RunnerOptions options;
        options.risk = setup.risk;
        options.risk->shorts = setup.paper.allow_short;  // as the factory
        options.trade_log = setup.log;
        options.state_store = std::make_shared<DiskState>(disk);
        options.account_state = options.state_store;
        options.account_resumed = resumed.has_value();
        options.resume_quote_wait = std::chrono::milliseconds(0);
        runner = std::make_unique<strategy::Runner>(
            mMarket, venue, std::make_unique<strategy::Breakout>(setup.params),
            options, clock);
        begun = runner->Begin();
        ExpectOk(begun);
        runner->Drain();
    }

    void Quote(const char* bid, const char* ask) {
        for (const auto& callback : mMarket->quote_callbacks) {
            callback(mMarket->Quote(bid, ask));
        }
        runner->Drain();
    }
    // The bar of `hour` closes.
    void Bar(int hour) {
        mMarket->now = Hour(hour + 1);
        mMarket->bar_callback(kSymbol, Timeframe::kH1,
                              mMarket->bars[static_cast<std::size_t>(hour)]);
        runner->Drain();
    }

    Decimal Held() const {
        for (const auto& position : venue->Account().positions) {
            if (position.symbol == kSymbol) {
                return position.quantity;
            }
        }
        return {};
    }
    // Resting orders that close what is held.
    std::vector<types::OrderStatus> Closers() const {
        std::vector<types::OrderStatus> out;
        for (const auto& order : venue->GetOpenOrders().value()) {
            if (!Held().IsZero() &&
                (order.side == Side::kSell) == (Held().Sign() > 0)) {
                out.push_back(order);
            }
        }
        return out;
    }

    std::shared_ptr<DiskAccount> account;
    std::shared_ptr<PaperTradingVenue> venue;
    std::unique_ptr<strategy::Runner> runner;
    types::Result<void> begun;

   private:
    std::shared_ptr<Market> mMarket;
};

// Hours 0-3 have ranges 4, 3, 5 and 4; hour 4 is an NR4 with high 13 and low
// 11: a buy stop at 13.01, its stop at 10.98, a target 2 above the entry.
// The bars after it are quiet.
std::shared_ptr<Market> Nr4() {
    const std::vector<std::array<const char*, 4>> shapes = {
        {"12", "14", "10", "12"},     {"12", "13", "10", "12"},
        {"12", "15", "10", "12"},     {"12", "14", "10", "12"},
        {"12", "13", "11", "12"},     {"12", "14", "11.5", "13.5"},
        {"13.5", "14", "13", "13.5"}, {"13.5", "14", "12.5", "13.5"},
        {"13.5", "14", "13", "13.5"}, {"13.5", "14", "12.5", "13.5"},
    };
    auto market = std::make_shared<Market>();
    for (std::size_t i = 0; i < shapes.size(); ++i) {
        types::Bar bar;
        bar.open_time = Hour(static_cast<int>(i));
        bar.open = D(shapes[i][0]);
        bar.high = D(shapes[i][1]);
        bar.low = D(shapes[i][2]);
        bar.close = D(shapes[i][3]);
        market->bars.push_back(bar);
    }
    market->now = Hour(4, 30);
    return market;
}

// The same upside down about 25: a short triggers at 11.99, its stop 14.02.
std::shared_ptr<Market> Nr4Short() {
    auto market = Nr4();
    const Decimal about = D("25");
    for (auto& bar : market->bars) {
        const Decimal high = bar.high;
        bar.open = about - bar.open;
        bar.high = about - bar.low;
        bar.low = about - high;
        bar.close = about - bar.close;
    }
    return market;
}

Session::Setup Defaults() {
    Session::Setup setup;
    setup.params.symbol = kSymbol;
    setup.params.quantity = D("1");
    setup.params.timeframe = Timeframe::kH1;
    setup.params.arm_bars = 3;
    setup.paper.slippage = D("0");
    setup.risk = trading::RiskLimits{};
    setup.risk->max_daily_loss = D("1000");
    setup.risk->max_consecutive_losses = 3;
    return setup;
}

Decimal Cash(const Session& session) {
    return session.venue->Account().balances.at("USD");
}

// Sums the fills: what the account must hold if none was lost or doubled.
Decimal NetFilled(const Disk& disk) {
    Decimal net;
    std::set<std::string> ids;
    for (const auto& fill : disk.fills) {
        EXPECT_TRUE(ids.insert(fill.fill_id).second)
            << fill.fill_id << " recorded twice";
        net += fill.side == Side::kBuy ? fill.quantity : -fill.quantity;
    }
    return net;
}

// Killed while holding: the position, its cost, the cash and the stop are as
// they were, and the stop then closes the trade.
TEST(PaperAccountRun, AKilledRunComesBackHoldingWithItsStop) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    Decimal cash;
    {
        Session run(disk, market, Defaults());
        run.Bar(4);
        run.Quote("13.05", "13.06");
        ASSERT_EQ(run.Held(), D("1"));
        ASSERT_EQ(run.Closers().size(), 1u);
        EXPECT_EQ(run.Closers()[0].stop_price, D("10.98"));
        cash = Cash(run);
        disk->die_after = disk->writes;  // kill -9
    }
    disk->die_after.reset();
    const auto fills = disk->fills.size();
    market->now = Hour(5, 30);
    Session run(disk, market, Defaults());
    EXPECT_EQ(run.Held(), D("1"));
    EXPECT_EQ(Cash(run), cash);
    EXPECT_EQ(run.venue->Account().positions.at(0).average_price, D("13.06"));
    EXPECT_EQ(disk->fills.size(), fills);
    ASSERT_EQ(run.Closers().size(), 1u);
    EXPECT_EQ(run.Closers()[0].stop_price, D("10.98"));
    EXPECT_EQ(run.Closers()[0].quantity, D("1"));
    // Nothing is entered beside it, and the stop ends it.
    run.Bar(5);
    EXPECT_EQ(run.Closers().size(), 1u);
    run.Quote("10.90", "10.91");
    EXPECT_EQ(run.Held(), D("0"));
    EXPECT_EQ(NetFilled(*disk), D("0"));
    EXPECT_EQ(disk->fills.size(), fills + 1);
}

// The price passed the stop while nothing ran: it fills at the first quote,
// below the stop, as a gap does.
TEST(PaperAccountRun, AStopPassedWhileDownFillsAtTheFirstQuote) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    {
        Session run(disk, market, Defaults());
        run.Bar(4);
        run.Quote("13.05", "13.06");
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    market->now = Hour(5, 30);
    market->first_quote = market->Quote("9.50", "9.51");
    Session run(disk, market, Defaults());
    EXPECT_EQ(run.Held(), D("0"));
    ASSERT_EQ(disk->fills.size(), 2u);
    EXPECT_EQ(disk->fills.back().price, D("9.50"));
    // The trade is over: the next setup is looked for as usual.
    EXPECT_FALSE(run.runner->HookError());
}

// The first six hours of every day.
class SixHours : public types::TradingCalendar {
   public:
    std::optional<types::TradingDay> On(
        std::chrono::year_month_day date) const override {
        const types::Timestamp start = std::chrono::sys_days(date);
        const auto end = start + std::chrono::hours(6);
        return types::TradingDay{start, start, end, end};
    }
    std::chrono::year_month_day DateAt(types::Timestamp t) const override {
        return std::chrono::floor<std::chrono::days>(t);
    }
};

// An intraday setup ends with its session, which the run did not see end.
TEST(PaperAccountRun, AnIntradaySetupDoesNotSpanTheNight) {
    for (const bool next_day : {false, true}) {
        auto disk = std::make_shared<Disk>();
        auto market = Nr4();
        market->hours = std::make_shared<types::MarketHours>(
            std::make_shared<SixHours>(), false);
        market->bars.resize(5);
        {
            Session run(disk, market, Defaults());
            run.Bar(4);
            ASSERT_EQ(run.venue->GetOpenOrders()->size(), 1u);
            disk->die_after = disk->writes;
        }
        disk->die_after.reset();
        market->now = next_day ? Hour(24, 30) : Hour(5, 30);
        market->first_quote = market->Quote("12.50", "12.51");
        Session run(disk, market, Defaults());
        EXPECT_EQ(run.venue->GetOpenOrders()->size(), next_day ? 0u : 1u);
    }
}

// The price is past a resting target at the restart: sold there, not left to
// the next bar's close.
TEST(PaperAccountRun, ATargetPassedWhileDownIsTaken) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    auto setup = Defaults();
    setup.params.resting_target = true;
    {
        Session run(disk, market, setup);
        run.Bar(4);
        run.Quote("13.05", "13.06");
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    market->first_quote = market->Quote("15.20", "15.21");
    Session run(disk, market, setup);
    EXPECT_EQ(run.Held(), D("0"));
    EXPECT_EQ(disk->fills.back().price, D("15.20"));
    EXPECT_TRUE(run.venue->GetOpenOrders()->empty());
}

// Taken up while the market is closed: a target the price is past at the open
// is sold there, one it is not rests again. A quote from long before the open
// sells nothing: the stop rests alone, and the bar's close is the target.
TEST(PaperAccountRun, ATargetPassedByTheOpenIsTakenThere) {
    enum class Price { kPast, kShort, kOld };
    for (const auto price : {Price::kPast, Price::kShort, Price::kOld}) {
        auto disk = std::make_shared<Disk>();
        auto market = Nr4();
        market->hours = std::make_shared<types::MarketHours>(
            std::make_shared<SixHours>(), false);
        market->bars.resize(5);
        auto setup = Defaults();
        setup.params.resting_target = true;
        {
            Session run(disk, market, setup);
            run.Bar(4);
            run.Quote("13.05", "13.06");
            ASSERT_EQ(run.Closers().size(), 2u);
            disk->die_after = disk->writes;
        }
        disk->die_after.reset();
        market->now = Hour(23, 30);
        market->first_quote = price == Price::kShort
                                  ? market->Quote("13.50", "13.51")
                                  : market->Quote("15.20", "15.21");
        Session run(disk, market, setup);
        ASSERT_EQ(run.Held(), D("1"));  // closed: nothing can be sent
        EXPECT_TRUE(run.Closers().empty());
        market->now = Hour(24) - std::chrono::seconds(20);
        if (price == Price::kPast) {
            run.Quote("15.30", "15.31");
        }
        ASSERT_EQ(run.Held(), D("1"));
        market->now = Hour(24);
        run.runner->Drain();
        const bool sold = price == Price::kPast;
        EXPECT_EQ(run.Held(), sold ? D("0") : D("1"));
        EXPECT_EQ(run.Closers().size(), sold                     ? 0u
                                        : price == Price::kShort ? 2u
                                                                 : 1u);
        if (sold) {
            EXPECT_EQ(disk->fills.back().price, D("15.30"));
        }
    }
}

// The stop of a pair placed again fills at once: it is known as the stop, so
// a stop-and-reverse reverses.
TEST(PaperAccountRun, AStopOfAPairPassedWhileDownReverses) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    auto setup = Defaults();
    setup.params.resting_target = true;
    setup.params.reverse = true;
    setup.paper.allow_short = true;
    {
        Session run(disk, market, setup);
        run.Bar(4);
        run.Quote("13.05", "13.06");
        ASSERT_EQ(run.Closers().size(), 2u);
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    market->first_quote = market->Quote("10.90", "10.91");
    setup.log = std::make_shared<kestrel::testing::FakeTradeLog>();
    Session run(disk, market, setup);
    EXPECT_EQ(run.Held(), D("-1"));
    EXPECT_FALSE(run.Closers().empty());
    // The recorded P&L has the short too.
    run.runner->End();
    ASSERT_FALSE(setup.log->snapshots.empty());
    EXPECT_EQ(setup.log->snapshots.back().second.at(0).quantity, D("-1"));
}

// The bar the entry filled in closed while down: its close moves the stop to
// breakeven, though it does not count as held.
TEST(PaperAccountRun, TheEntryBarsCloseCountsWhileDown) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    auto setup = Defaults();
    setup.params.target_multiple = D("5");
    setup.params.breakeven_r = D("1");
    market->bars[5].high = D("16");
    market->bars[5].close = D("15.90");
    {
        Session run(disk, market, setup);
        run.Bar(4);
        market->now = Hour(5, 10);
        run.Quote("13.05", "13.06");
        ASSERT_EQ(run.Closers()[0].stop_price, D("10.98"));
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    market->now = Hour(6, 15);
    market->first_quote = market->Quote("15.80", "15.81");
    Session run(disk, market, setup);
    ASSERT_EQ(run.Closers().size(), 1u);
    EXPECT_EQ(run.Closers()[0].stop_price, D("13.06"));
}

// With no quote yet (a weekend), what is held is recorded at the last close.
TEST(PaperAccountRun, AHeldPositionIsMarkedBeforeTheFirstQuote) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    {
        Session run(disk, market, Defaults());
        run.Bar(4);
        run.Quote("13.05", "13.06");
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    market->now = Hour(6, 30);
    auto setup = Defaults();
    setup.log = std::make_shared<kestrel::testing::FakeTradeLog>();
    setup.log->run_id = 7;
    Session run(disk, market, setup);
    run.runner->End();
    ASSERT_FALSE(setup.log->snapshots.empty());
    const auto& rows = setup.log->snapshots.back().second;
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].mark_price, D("13.5"));
    EXPECT_EQ(rows[0].unrealized, D("0.44"));
}

// The stop and target pair is placed again whole.
TEST(PaperAccountRun, AnOcoPairIsPlacedAgain) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    auto setup = Defaults();
    setup.params.resting_target = true;
    std::vector<types::OrderStatus> before;
    {
        Session run(disk, market, setup);
        run.Bar(4);
        run.Quote("13.05", "13.06");
        before = run.Closers();
        ASSERT_EQ(before.size(), 2u);
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    Session run(disk, market, setup);
    const auto after = run.Closers();
    ASSERT_EQ(after.size(), 2u);
    EXPECT_FALSE(after[0].oco_id.empty());
    EXPECT_EQ(after[0].oco_id, after[1].oco_id);
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(after[i].type, before[i].type);
        EXPECT_EQ(after[i].limit_price, before[i].limit_price);
        EXPECT_EQ(after[i].stop_price, before[i].stop_price);
    }
    run.Quote("15.20", "15.21");  // the target; the stop goes with it
    EXPECT_EQ(run.Held(), D("0"));
    EXPECT_TRUE(run.venue->GetOpenOrders()->empty());
    EXPECT_EQ(NetFilled(*disk), D("0"));
}

TEST(PaperAccountRun, AShortComesBackWithItsCollateralAndStop) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4Short();
    auto setup = Defaults();
    setup.params.direction = strategy::BreakoutParams::Direction::kShort;
    setup.paper.allow_short = true;
    PaperAccountState before;
    {
        Session run(disk, market, setup);
        run.Bar(4);
        run.Quote("11.95", "11.96");
        ASSERT_EQ(run.Held(), D("-1"));
        before = run.venue->Account();
        ASSERT_EQ(before.shorts.size(), 1u);
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    Session run(disk, market, setup);
    const auto after = run.venue->Account();
    ASSERT_EQ(after.shorts.size(), 1u);
    EXPECT_EQ(after.shorts[0].collateral, before.shorts[0].collateral);
    EXPECT_EQ(after.balances, before.balances);
    ASSERT_EQ(run.Closers().size(), 1u);
    EXPECT_EQ(run.Closers()[0].stop_price, D("14.02"));
    run.Quote("14.05", "14.06");
    EXPECT_EQ(run.Held(), D("0"));
    // The collateral is free again.
    for (const auto& balance : run.venue->GetBalances().value()) {
        EXPECT_EQ(balance.locked, D("0")) << balance.asset;
    }
}

// Killed after every single write of a whole trade, long and short: whatever
// was on disk, the next run holds what the fills say with one stop for all
// of it (or is flat), and sees the trade through.
TEST(PaperAccountRun, AKillAfterAnyWriteLosesAndDoublesNothing) {
    struct Leg {
        bool is_short;
        const char* entry[2];
        const char* quiet[2];
        const char* stopped[2];
    };
    const Leg legs[] = {
        {false, {"13.05", "13.06"}, {"13.40", "13.41"}, {"10.90", "10.91"}},
        {true, {"11.95", "11.96"}, {"11.60", "11.61"}, {"14.10", "14.11"}},
    };
    for (const auto& leg : legs) {
        auto setup = Defaults();
        setup.paper.allow_short = leg.is_short;
        if (leg.is_short) {
            setup.params.direction =
                strategy::BreakoutParams::Direction::kShort;
        }
        const auto steps = std::vector<std::function<void(Session&)>>{
            [](Session& run) { run.Bar(4); },
            [&](Session& run) { run.Quote(leg.entry[0], leg.entry[1]); },
            [&](Session& run) { run.Quote(leg.quiet[0], leg.quiet[1]); },
            [](Session& run) { run.Bar(5); },
            [&](Session& run) { run.Quote(leg.stopped[0], leg.stopped[1]); },
        };
        bool died = true;
        int killed_holding = 0;
        for (int n = 1; died; ++n) {
            SCOPED_TRACE((leg.is_short ? "short, " : "long, ") +
                         std::to_string(n) + " writes");
            auto disk = std::make_shared<Disk>();
            auto market = leg.is_short ? Nr4Short() : Nr4();
            disk->die_after = n;
            std::size_t next = 0;
            {
                Session run(disk, market, setup);
                while (next < steps.size() && !disk->Dead()) {
                    steps[next++](run);
                }
            }
            died = disk->Dead();
            if (!died) {
                EXPECT_EQ(NetFilled(*disk), D("0"));
                EXPECT_EQ(disk->fills.size(), 2u);
                break;
            }
            disk->die_after.reset();
            Session run(disk, market, setup);
            EXPECT_EQ(run.Held(), NetFilled(*disk));
            if (!run.Held().IsZero()) {
                ++killed_holding;
                ASSERT_EQ(run.Closers().size(), 1u);
                EXPECT_EQ(run.Closers()[0].quantity, run.Held().Abs());
                EXPECT_EQ(run.Closers()[0].stop_price,
                          leg.is_short ? D("14.02") : D("10.98"));
            }
            while (next < steps.size()) {
                steps[next++](run);
            }
            EXPECT_EQ(run.Held(), D("0"));
            EXPECT_EQ(NetFilled(*disk), D("0"));
            EXPECT_FALSE(run.runner->HookError());
        }
        // Between the entry's fill and the trade's save, and after it.
        EXPECT_GE(killed_holding, 2);
    }
}

// The bars that closed meanwhile count towards max_hold_bars: hours 6 and 7
// here (hour 5 is the bar the entry filled in, which does not).
TEST(PaperAccountRun, BarsMissedWhileDownCountAsHeld) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    auto setup = Defaults();
    setup.params.max_hold_bars = 2;
    {
        Session run(disk, market, setup);
        run.Bar(4);
        run.Quote("13.05", "13.06");
        run.Bar(5);
        ASSERT_EQ(run.Held(), D("1"));
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    market->now = Hour(8, 30);
    market->first_quote = market->Quote("13.50", "13.51");
    Session run(disk, market, setup);
    EXPECT_EQ(run.Held(), D("0"));
    EXPECT_EQ(disk->fills.back().price, D("13.50"));
}

// A setup still in force is armed again for the bars it has left.
TEST(PaperAccountRun, AnArmedEntryIsPlacedAgainUntilItExpires) {
    for (const int missed : {1, 3}) {
        auto disk = std::make_shared<Disk>();
        auto market = Nr4();
        {
            Session run(disk, market, Defaults());
            run.Bar(4);
            ASSERT_EQ(run.venue->GetOpenOrders()->size(), 1u);
            disk->die_after = disk->writes;
        }
        disk->die_after.reset();
        market->now = Hour(5 + missed, 30);
        for (std::size_t i = 5; i < market->bars.size(); ++i) {
            market->bars[i].high = D("13");  // short of the trigger
        }
        market->first_quote = market->Quote("12.50", "12.51");
        Session run(disk, market, Defaults());
        const auto open = run.venue->GetOpenOrders().value();
        ASSERT_EQ(open.size(), missed == 1 ? 1u : 0u);
        if (missed == 1) {
            EXPECT_EQ(open[0].side, Side::kBuy);
            EXPECT_EQ(open[0].stop_price, D("13.01"));
        }
    }
}

// The entry's price passed while nothing ran: not bought late, whether a bar
// that closed shows it or only the quote does, long and short.
TEST(PaperAccountRun, AnEntryPassedWhileDownIsNotTakenLate) {
    struct Case {
        bool is_short;
        int hour;         // of the restart
        const char* bid;  // null: no quote has come to check with
        const char* ask;
    };
    for (const auto& c :
         {Case{false, 5, "14.90", "14.91"}, Case{false, 6, "12.50", "12.51"},
          Case{false, 5, nullptr, nullptr}, Case{true, 5, "10.00", "10.01"},
          Case{true, 6, "12.50", "12.51"}}) {
        SCOPED_TRACE((c.is_short ? "short, hour " : "long, hour ") +
                     std::to_string(c.hour));
        auto disk = std::make_shared<Disk>();
        auto market = c.is_short ? Nr4Short() : Nr4();
        auto setup = Defaults();
        setup.paper.allow_short = c.is_short;
        if (c.is_short) {
            setup.params.direction =
                strategy::BreakoutParams::Direction::kShort;
        }
        {
            Session run(disk, market, setup);
            run.Bar(4);
            ASSERT_EQ(run.venue->GetOpenOrders()->size(), 1u);
            disk->die_after = disk->writes;
        }
        disk->die_after.reset();
        market->now = Hour(c.hour, 30);
        if (c.bid) {
            market->first_quote = market->Quote(c.bid, c.ask);
        }
        Session run(disk, market, setup);
        EXPECT_EQ(run.Held(), D("0"));
        EXPECT_TRUE(run.venue->GetOpenOrders()->empty());
        EXPECT_TRUE(disk->fills.empty());
    }
}

// A bar missed closed far enough up for the breakeven stop, and the newest
// did not: the stop is where the run would have moved it.
TEST(PaperAccountRun, ABreakevenMoveMissedWhileDownIsMade) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    auto setup = Defaults();
    setup.params.target_multiple = D("5");
    setup.params.breakeven_r = D("1");
    market->bars[6].high = D("16");
    market->bars[6].close = D("15.90");
    {
        Session run(disk, market, setup);
        run.Bar(4);
        run.Quote("13.05", "13.06");
        run.Bar(5);
        ASSERT_EQ(run.Closers().size(), 1u);
        ASSERT_EQ(run.Closers()[0].stop_price, D("10.98"));
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    market->now = Hour(8, 30);
    market->first_quote = market->Quote("13.50", "13.51");
    Session run(disk, market, setup);
    EXPECT_EQ(run.Held(), D("1"));
    ASSERT_EQ(run.Closers().size(), 1u);
    EXPECT_EQ(run.Closers()[0].stop_price, D("13.06"));
}

// A setup counting closes goes on if it missed none, and is dropped if not.
TEST(PaperAccountRun, AWatchedSetupGoesOnOnlyWithEveryCloseSeen) {
    for (const int hour : {5, 6}) {
        auto disk = std::make_shared<Disk>();
        auto market = Nr4();
        auto setup = Defaults();
        setup.params.confirm = strategy::BreakoutParams::Confirm::kCloses;
        setup.params.confirm_closes = 1;
        setup.params.confirm_percent = D("0");
        {
            Session run(disk, market, setup);
            run.Bar(4);
            disk->die_after = disk->writes;
        }
        disk->die_after.reset();
        market->now = Hour(hour, 30);
        market->first_quote = market->Quote("13.50", "13.51");
        Session run(disk, market, setup);
        EXPECT_EQ(run.Held(), D("0"));
        run.Bar(hour);  // closes at 13.5, above the range
        EXPECT_EQ(run.Held(), hour == 5 ? D("1") : D("0"));
    }
}

// Holding something no saved trade explains, the strategy trades nothing
// rather than open a second trade beside it.
TEST(PaperAccountRun, AnUnexplainedPositionIsNotTraded) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    {
        Session run(disk, market, Defaults());
        run.Bar(4);
        run.Quote("13.05", "13.06");
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    disk->state.erase(std::string("breakout/") + kSymbol);
    Session run(disk, market, Defaults());
    run.Bar(5);
    run.Quote("13.05", "13.06");
    EXPECT_EQ(run.Held(), D("1"));
    EXPECT_TRUE(run.venue->GetOpenOrders()->empty());
}

// The recorded P&L goes on from the account's, not from zero.
TEST(PaperAccountRun, RecordedPnlGoesOnAcrossTheRestart) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    {
        Session run(disk, market, Defaults());
        run.Bar(4);
        run.Quote("13.05", "13.06");
        run.Quote("10.90", "10.91");
        ASSERT_EQ(run.Held(), D("0"));
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    const Decimal realized = disk->Account().positions.at(0).realized_pnl;
    EXPECT_LT(realized, D("-2"));
    auto setup = Defaults();
    setup.log = std::make_shared<kestrel::testing::FakeTradeLog>();
    setup.log->run_id = 7;
    Session run(disk, market, setup);
    run.runner->End();
    ASSERT_FALSE(setup.log->snapshots.empty());
    const auto& rows = setup.log->snapshots.back().second;
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].realized, realized);
}

// The losses before the restart count: a third one in a row stops entries.
TEST(PaperAccountRun, TheRiskLimitsCountOnAcrossTheRestart) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    auto setup = Defaults();
    setup.risk->max_consecutive_losses = 1;
    {
        Session run(disk, market, setup);
        run.Bar(4);
        run.Quote("13.05", "13.06");
        // Killed with the counters not saved since the loss.
        const auto counters = disk->state.at("risk_counters");
        run.Quote("10.90", "10.91");
        ASSERT_EQ(run.Held(), D("0"));
        disk->state["risk_counters"] = counters;
        disk->die_after = disk->writes;
    }
    disk->die_after.reset();
    Session run(disk, market, setup);
    run.Quote("12.00", "12.01");
    types::OrderRequest buy;
    buy.symbol = kSymbol;
    buy.side = Side::kBuy;
    buy.type = OrderType::kMarket;
    buy.quantity = D("1");
    const auto placed = run.runner->RiskGate()->PlaceOrder(buy);
    ASSERT_FALSE(placed);
    EXPECT_EQ(placed.error().category, ErrorCategory::kRejected);

    // Counters that cannot be read stop the run: a limit that forgets its
    // losses is no limit.
    disk->state["risk_counters"] = "{\"day\":1}";
    auto venue = std::make_shared<PaperTradingVenue>(
        market, setup.paper, [market] { return market->now; });
    const auto resumed = disk->Account();
    const auto account = std::make_shared<DiskAccount>(disk);
    ASSERT_OK(venue->UseAccount(account, &resumed));
    strategy::RunnerOptions options;
    options.risk = setup.risk;
    options.account_state = std::make_shared<DiskState>(disk);
    options.account_resumed = true;
    options.resume_quote_wait = std::chrono::milliseconds(0);
    strategy::Runner refused(market, venue,
                             std::make_unique<strategy::Breakout>(setup.params),
                             options, [market] { return market->now; });
    const auto begun = refused.Begin();
    ASSERT_FALSE(begun);
    EXPECT_EQ(begun.error().category, ErrorCategory::kParse);
    EXPECT_EQ(account->saves, 0);  // nor is the account taken
}

// ---------------------------------------------------------------------------
// The venue alone
// ---------------------------------------------------------------------------

struct VenueFixture {
    std::shared_ptr<Market> market = Nr4();
    std::shared_ptr<Disk> disk = std::make_shared<Disk>();
    std::shared_ptr<DiskAccount> account = std::make_shared<DiskAccount>(disk);
    trading::PaperOptions options;

    std::unique_ptr<PaperTradingVenue> Make() {
        return std::make_unique<PaperTradingVenue>(
            market, options, [this] { return market->now; });
    }
    static types::OrderRequest Order(Side side, const char* quantity) {
        types::OrderRequest request;
        request.symbol = kSymbol;
        request.side = side;
        request.type = OrderType::kMarket;
        request.quantity = D(quantity);
        return request;
    }
};

TEST(PaperAccountVenue, AFillIsSavedBeforeItIsReported) {
    VenueFixture f;
    auto venue = f.Make();
    ASSERT_OK(venue->UseAccount(f.account, nullptr));
    EXPECT_FALSE(f.disk->account);  // only once the run is ready
    ASSERT_OK(venue->ClaimAccount());
    ASSERT_TRUE(f.disk->account);  // saved as it was opened
    std::size_t on_disk = 0;
    auto sub = venue->StreamExecutions([&](const auto& update) {
        if (update.fill) {
            on_disk = f.disk->fills.size();
        }
    });
    ASSERT_OK(sub);
    venue->OnQuote(f.market->Quote("100", "101"));
    ASSERT_OK(venue->PlaceOrder(VenueFixture::Order(Side::kBuy, "1")));
    EXPECT_EQ(f.disk->fills.size(), 1u);
    EXPECT_EQ(on_disk, 1u);
}

TEST(PaperAccountVenue, AFailedSaveIsTriedAgainWithTheFillsItMissed) {
    VenueFixture f;
    auto venue = f.Make();
    ASSERT_OK(venue->UseAccount(f.account, nullptr));
    venue->OnQuote(f.market->Quote("100", "101"));
    f.account->fail = true;
    ASSERT_OK(venue->PlaceOrder(VenueFixture::Order(Side::kBuy, "1")));
    EXPECT_TRUE(f.disk->fills.empty());
    const int saves = f.account->saves;
    venue->OnQuote(f.market->Quote("100", "101"));
    EXPECT_EQ(f.account->saves, saves);  // not at every quote
    f.account->fail = false;
    f.market->now += std::chrono::seconds(6);
    venue->OnQuote(f.market->Quote("100", "101"));
    EXPECT_EQ(f.disk->fills.size(), 1u);
    EXPECT_EQ(f.disk->Account().balances.at("BTC"), D("1"));
    ASSERT_OK(venue->PlaceOrder(VenueFixture::Order(Side::kSell, "1")));
    EXPECT_EQ(f.disk->fills.size(), 2u);  // each once
}

TEST(PaperAccountVenue, OnceAnotherProcessHasTheAccountNothingTrades) {
    VenueFixture f;
    auto venue = f.Make();
    ASSERT_OK(venue->UseAccount(f.account, nullptr));
    venue->OnQuote(f.market->Quote("100", "101"));
    f.account->fail = f.account->lost = true;
    // Fills here, and finds the account gone as it saves.
    ASSERT_OK(venue->PlaceOrder(VenueFixture::Order(Side::kBuy, "1")));
    const auto refused =
        venue->PlaceOrder(VenueFixture::Order(Side::kBuy, "1"));
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().category, ErrorCategory::kRejected);
    const int saves = f.account->saves;
    f.market->now += std::chrono::hours(1);
    venue->OnQuote(f.market->Quote("100", "101"));
    EXPECT_EQ(f.account->saves, saves);
}

// Nor does an order still on its way when the account was lost.
TEST(PaperAccountVenue, AnOrderInFlightWhenTheAccountIsLostDoesNotFill) {
    VenueFixture f;
    f.options.order_latency = std::chrono::seconds(2);
    auto venue = f.Make();
    ASSERT_OK(venue->UseAccount(f.account, nullptr));
    venue->OnQuote(f.market->Quote("100", "101"));
    ASSERT_OK(venue->PlaceOrder(VenueFixture::Order(Side::kBuy, "1")));
    f.market->now += std::chrono::seconds(1);
    const auto second = venue->PlaceOrder(VenueFixture::Order(Side::kBuy, "1"));
    ASSERT_OK(second);
    f.account->fail = f.account->lost = true;
    f.market->now += std::chrono::seconds(1);
    venue->OnQuote(f.market->Quote("100", "101"));  // the first: lost here
    f.market->now += std::chrono::seconds(5);
    const auto status = venue->GetOrder(second->order_id);
    ASSERT_OK(status);
    EXPECT_EQ(status->filled_quantity, D("0"));
    EXPECT_EQ(venue->Account().balances.at("BTC"), D("1"));
}

// A feed sends the bid and the ask apart; one alone fills only one way.
TEST(PaperAccountVenue, AQuoteCountsOnceItCanFillBothWays) {
    VenueFixture f;
    auto venue = f.Make();
    auto quote = f.market->Quote("100", "101");
    quote.ask.reset();
    venue->OnQuote(quote);
    EXPECT_FALSE(venue->LastQuote(kSymbol));
    quote.last = D("100.5");
    venue->OnQuote(quote);
    EXPECT_TRUE(venue->LastQuote(kSymbol));
    venue->OnQuote(f.market->Quote("100", "101"));
    EXPECT_EQ(venue->LastQuote(kSymbol)->ask, D("101"));
}

// The borrow fee of the time nothing ran is charged when it runs again.
TEST(PaperAccountVenue, AShortsBorrowIsChargedForTheTimeDown) {
    VenueFixture f;
    f.options.allow_short = true;
    f.options.short_borrow_rate = D("0.5");
    f.options.slippage = D("0");
    auto borrow_after = [&](bool restart) {
        VenueFixture g;
        g.options = f.options;
        auto venue = g.Make();
        ExpectOk(venue->UseAccount(g.account, nullptr));
        venue->OnQuote(g.market->Quote("100", "101"));
        ExpectOk(venue->PlaceOrder(VenueFixture::Order(Side::kSell, "10")));
        if (restart) {
            venue.reset();
            const auto saved = g.disk->Account();
            venue = g.Make();
            ExpectOk(venue->UseAccount(g.account, &saved));
        }
        g.market->now += std::chrono::hours(48);
        venue->OnQuote(g.market->Quote("100", "101"));
        return venue->Account();
    };
    const auto kept = borrow_after(false);
    const auto restarted = borrow_after(true);
    ASSERT_EQ(kept.shorts.size(), 1u);
    EXPECT_GT(kept.shorts[0].unsettled_borrow, D("2"));
    ASSERT_EQ(restarted.shorts.size(), 1u);
    EXPECT_EQ(restarted.shorts[0].unsettled_borrow,
              kept.shorts[0].unsettled_borrow);
    EXPECT_EQ(restarted.balances, kept.balances);
}

// A run that never got to trade saves nothing, not even its short's borrow.
TEST(PaperAccountVenue, AFailedStartSavesNothing) {
    VenueFixture f;
    f.options.allow_short = true;
    f.options.short_borrow_rate = D("0.5");
    {
        auto venue = f.Make();
        ASSERT_OK(venue->UseAccount(f.account, nullptr));
        venue->OnQuote(f.market->Quote("100", "101"));
        ASSERT_OK(venue->PlaceOrder(VenueFixture::Order(Side::kSell, "10")));
    }
    const auto saved = f.disk->Account();
    const int saves = f.account->saves;
    f.market->now += std::chrono::hours(2);
    {
        auto venue = f.Make();
        ASSERT_OK(venue->UseAccount(f.account, &saved));
        venue->OnQuote(f.market->Quote("100", "101"));
        EXPECT_GT(venue->Account().shorts.at(0).unsettled_borrow, D("0"));
    }
    EXPECT_EQ(f.account->saves, saves);
}

// Nor does one that could not make the account its own, later on.
TEST(PaperAccountVenue, AFailedClaimIsNotTriedAgain) {
    VenueFixture f;
    kestrel::testing::Notices notices;
    {
        auto venue = f.Make();
        ASSERT_OK(venue->UseAccount(f.account, nullptr));
        f.account->fail = true;
        const auto claimed = venue->ClaimAccount();
        ASSERT_FALSE(claimed);
        EXPECT_EQ(claimed.error().message,
                  "cannot save the paper account: [network] down");
        EXPECT_EQ(notices.Count(""), 0u);  // none that says it tries again
        f.account->fail = false;
        f.market->now += std::chrono::minutes(1);
        venue->OnQuote(f.market->Quote("100", "101"));
    }
    EXPECT_FALSE(f.disk->account);
    EXPECT_EQ(f.account->saves, 1);
}

// A run with nothing to save finds out too that the account was taken.
TEST(PaperAccountVenue, KeepingTheAccountFindsItTaken) {
    VenueFixture f;
    auto venue = f.Make();
    ASSERT_OK(venue->UseAccount(f.account, nullptr));
    venue->KeepAccount();
    EXPECT_EQ(f.account->keeps, 0);  // not its own yet
    ASSERT_OK(venue->ClaimAccount());
    venue->OnQuote(f.market->Quote("100", "101"));
    f.account->fail = true;  // cannot tell: trading goes on
    venue->KeepAccount();
    f.account->fail = false;
    ASSERT_OK(venue->PlaceOrder(VenueFixture::Order(Side::kBuy, "1")));
    f.account->taken = true;
    venue->KeepAccount();
    EXPECT_EQ(f.account->keeps, 2);
    EXPECT_FALSE(venue->PlaceOrder(VenueFixture::Order(Side::kBuy, "1")));
    venue->KeepAccount();
    EXPECT_EQ(f.account->keeps, 2);
}

// The runner does so once a minute.
TEST(PaperAccountRun, TheAccountIsKeptWhileNothingTrades) {
    auto disk = std::make_shared<Disk>();
    auto market = Nr4();
    Session run(disk, market, Defaults());
    const int before = run.account->keeps;
    market->now += std::chrono::seconds(59);
    run.runner->Drain();
    EXPECT_EQ(run.account->keeps, before);
    market->now += std::chrono::seconds(1);
    run.runner->Drain();
    run.runner->Drain();
    EXPECT_EQ(run.account->keeps, before + 1);
}

// What goes with the account is not written by a run that lost it.
TEST(PaperAccountStateStore, WritesNothingOnceTheAccountIsLost) {
    auto disk = std::make_shared<Disk>();
    auto account = std::make_shared<DiskAccount>(disk);
    db::PaperAccountStateStore state(std::make_shared<DiskState>(disk),
                                     account);
    ASSERT_OK(state.Save("a", "1"));
    account->lost = true;
    const auto saved = state.Save("a", "2");
    ASSERT_FALSE(saved);
    EXPECT_EQ(saved.error().category, ErrorCategory::kRejected);
    EXPECT_FALSE(state.Erase("a"));
    EXPECT_EQ(state.Load("a").value(), "1");
}

TEST(PaperAccountVenue, RefusesAShortItCannotCarry) {
    VenueFixture f;
    f.options.allow_short = true;
    {
        auto venue = f.Make();
        ASSERT_OK(venue->UseAccount(f.account, nullptr));
        venue->OnQuote(f.market->Quote("100", "101"));
        ASSERT_OK(venue->PlaceOrder(VenueFixture::Order(Side::kSell, "1")));
    }
    auto saved = f.disk->Account();
    f.options.allow_short = false;
    EXPECT_FALSE(f.Make()->UseAccount(f.account, &saved));
    f.options.allow_short = true;
    saved.shorts.clear();  // a short with no collateral
    EXPECT_FALSE(f.Make()->UseAccount(f.account, &saved));
}

TEST(PaperAccountJson, UnreadableTextIsAnError) {
    const char* const bad_balance =
        "{\"version\":1,\"next_order\":1,\"next_oco\":1,\"next_fill\":1,"
        "\"balances\":{\"USD\":\"x\"},\"shorts\":[],\"positions\":[],"
        "\"recent_fills\":[]}";
    for (const char* text : {"", "{}", "[]", "{\"version\":2}", bad_balance}) {
        const auto parsed = db::PaperAccountFromJson(text);
        ASSERT_FALSE(parsed) << text;
        EXPECT_EQ(parsed.error().category, ErrorCategory::kParse) << text;
    }
}

// ---------------------------------------------------------------------------
// The database
// ---------------------------------------------------------------------------

class PaperAccountStoreTest : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!kestrel::testing::DatabaseConfigured()) {
            GTEST_SKIP() << "KESTREL_TEST_DBNAME is not set";
        }
        auto connected = kestrel::testing::ConnectTestDatabase();
        ASSERT_OK(connected);
        database = *connected;
        options = kestrel::testing::TestConnectionOptions().value();
        name = kestrel::testing::CurrentTestPrefix();
        Clean();
        terms.venue = name;
        terms.strategies = {"breakout"};
        terms.initial_balances = {{"USD", D("10000")}};
        terms.default_quote_asset = "USD";
    }
    void TearDown() override {
        if (database) {
            Clean();
        }
    }
    void Clean() {
        ASSERT_OK(
            database->Query("DELETE FROM fills WHERE run_id IN "
                            "(SELECT run_id FROM runs WHERE venue = $1)",
                            {name}));
        ASSERT_OK(database->Query("DELETE FROM runs WHERE venue = $1", {name}));
        ASSERT_OK(database->Query("DELETE FROM paper_accounts WHERE name = $1",
                                  {name}));
    }
    types::Result<std::unique_ptr<db::PaperAccountStore>> Open(
        std::chrono::milliseconds wait = std::chrono::milliseconds(0)) {
        return db::PaperAccountStore::Open(options, name, terms, wait);
    }
    std::int64_t StartRun() {
        auto run = db::TradeStore::StartRun(
            database, {"breakout", name, "paper", Hour(1), {kSymbol}});
        ExpectOk(run);
        return *(*run)->RunId();
    }
    // The account the run is linked to, if any.
    std::optional<std::string> LinkedTo(std::int64_t run_id) {
        return database
            ->Query("SELECT paper_account_id FROM runs WHERE run_id = $1",
                    {std::to_string(run_id)})
            .value()
            .at(0)
            .at(0);
    }
    // Ends the connection that has the account, and its lock with it.
    void Drop() {
        ASSERT_OK(database->Query(
            "SELECT pg_terminate_backend(pid) FROM pg_locks "
            "WHERE locktype = 'advisory' AND pid <> pg_backend_pid() AND "
            "((classid::bigint << 32) | objid::bigint) = "
            "hashtextextended('kestrel paper account ' || $1, 0)",
            {name}));
    }
    std::size_t CountFills(std::int64_t run_id) {
        return database
            ->Query("SELECT fill_id FROM fills WHERE run_id = $1",
                    {std::to_string(run_id)})
            .value()
            .size();
    }
    static PaperAccountState State() {
        PaperAccountState state;
        state.balances = {{"USD", D("9000.5")}, {"BTC", D("-0.1")}};
        state.shorts.push_back({"BTC", kSymbol, "USD", D("1500"), D("1.25"),
                                D("0.000000001"), Hour(2), D("100")});
        state.positions.push_back({kSymbol, D("-0.1"), D("99"), D("-3")});
        state.next_order = 5;
        state.next_oco = 2;
        state.next_fill = 9;
        return state;
    }
    static types::Fill FillOf(const char* id) {
        types::Fill fill;
        fill.fill_id = id;
        fill.order_id = "o1";
        fill.symbol = kSymbol;
        fill.side = Side::kSell;
        fill.quantity = D("0.1");
        fill.price = D("99");
        fill.fee = D("0.04");
        fill.fee_asset = "USD";
        fill.time = Hour(2);
        return fill;
    }

    std::shared_ptr<db::Database> database;
    db::ConnectionOptions options;
    std::string name;
    db::PaperAccountTerms terms;
};

TEST_F(PaperAccountStoreTest, SavesTheAccountWithItsFillsAndReadsItBack) {
    const auto run_id = StartRun();
    auto state = State();
    state.recent_fills = {FillOf("f1")};
    {
        auto store = Open();
        ASSERT_OK(store);
        EXPECT_FALSE((*store)->Resumed());
        (*store)->LinkRun(run_id);
        EXPECT_FALSE(LinkedTo(run_id));  // not before the account is its own
        const std::vector<trading::PaperAccountStore::NewFill> fills = {
            {FillOf("f1"), run_id}, {FillOf("unrecorded"), 0}};
        ASSERT_OK((*store)->Save(state, fills));
        ASSERT_OK((*store)->Save(state, fills));  // as after a lost answer
        EXPECT_EQ(CountFills(run_id), 1u);
        EXPECT_EQ(LinkedTo(run_id), std::to_string((*store)->AccountId()));
        // A save whose fills cannot be recorded changes nothing.
        auto later = state;
        later.balances["USD"] = D("1");
        const std::vector<trading::PaperAccountStore::NewFill> bad = {
            {FillOf("f2"), -1}};  // no such run
        EXPECT_FALSE((*store)->Save(later, bad));
        EXPECT_FALSE((*store)->Lost());
    }
    auto store = Open(db::PaperAccountStore::kLockWait);
    ASSERT_OK(store);
    ASSERT_TRUE((*store)->Resumed());
    EXPECT_EQ(db::PaperAccountToJson(*(*store)->Resumed()),
              db::PaperAccountToJson(state));
    (*store)->LinkRun(-1);
    EXPECT_FALSE((*store)->Save(state, {}));
}

// Between saves too, the lock is taken again after a lost connection, and a
// process that was quicker is noticed.
TEST_F(PaperAccountStoreTest, KeepingItNeedsNoSave) {
    auto idle = Open();
    ASSERT_OK(idle);
    ASSERT_OK((*idle)->Save(State(), {}));
    ASSERT_OK((*idle)->Keep());
    const auto keep = [&] { return (*idle)->Keep().has_value(); };
    Drop();
    EXPECT_TRUE(keep());
    EXPECT_FALSE(Open());
    Drop();
    const auto run_id = StartRun();
    {
        // Opened, but never its own: the idle one still has it.
        auto failed = Open(db::PaperAccountStore::kLockWait);
        ASSERT_OK(failed);
        (*failed)->LinkRun(run_id);
        EXPECT_TRUE(keep());
        EXPECT_FALSE((*idle)->Lost());
    }
    EXPECT_FALSE(LinkedTo(run_id));
    auto next = Open(db::PaperAccountStore::kLockWait);
    ASSERT_OK(next);
    ASSERT_OK((*next)->Save(State(), {}));
    EXPECT_TRUE(keep());
    EXPECT_TRUE((*idle)->Lost());
}

TEST_F(PaperAccountStoreTest, OnlyOneProcessHasIt) {
    auto first = Open();
    ASSERT_OK(first);
    const auto second = Open();
    ASSERT_FALSE(second);
    EXPECT_EQ(second.error().category, ErrorCategory::kRejected);
    // The first loses its connection, and the lock with it; it takes the
    // lock again at its next save.
    Drop();
    auto saved = (*first)->Save(State(), {});
    if (!saved) {  // the drop may be noticed only by the statement
        saved = (*first)->Save(State(), {});
    }
    ASSERT_OK(saved);
    EXPECT_FALSE(Open());
    // Dropped again, and this time another process is quicker.
    Drop();
    auto third = Open(db::PaperAccountStore::kLockWait);
    ASSERT_OK(third);
    ASSERT_OK((*third)->Save(State(), {}));
    auto stale = State();
    stale.balances["USD"] = D("1");
    saved = (*first)->Save(stale, {});
    if (!(*first)->Lost()) {
        saved = (*first)->Save(stale, {});
    }
    EXPECT_FALSE(saved);
    EXPECT_TRUE((*first)->Lost());
    third->reset();
    auto fourth = Open(db::PaperAccountStore::kLockWait);
    ASSERT_OK(fourth);
    EXPECT_EQ((*fourth)->Resumed()->balances.at("USD"), D("9000.5"));
}

TEST_F(PaperAccountStoreTest, RefusesOtherTermsAndWhatItCannotRead) {
    {
        auto store = Open();
        ASSERT_OK(store);
        ASSERT_OK((*store)->Save(State(), {}));
    }
    const auto wait = db::PaperAccountStore::kLockWait;
    const auto original = terms;
    terms.initial_balances["USD"] = D("5000");
    terms.allow_short = true;
    auto refused = Open(wait);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().category, ErrorCategory::kInvalidArgument);
    EXPECT_NE(refused.error().message.find("allow_short, initial_balances"),
              std::string::npos)
        << refused.error().message;
    terms = original;
    terms.initial_balances["USD"] = D("10000.00");  // the same amount
    ASSERT_OK(Open(wait));
    ASSERT_OK(database->Query(
        "UPDATE paper_accounts SET state = 'junk' WHERE name = $1", {name}));
    refused = Open(wait);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().category, ErrorCategory::kParse);
    EXPECT_EQ(
        database
            ->Query("SELECT state FROM paper_accounts WHERE name = $1", {name})
            .value()[0][0],
        "junk");
}

// A run that opened the account and failed to start changes nothing: the one
// that lost its connection goes on, and an unused account takes new terms.
TEST_F(PaperAccountStoreTest, OnlyASaveTakesTheAccount) {
    const auto wait = db::PaperAccountStore::kLockWait;
    ASSERT_OK(Open(wait));
    terms.initial_balances["USD"] = D("5000");
    auto running = Open(wait);
    ASSERT_OK(running);
    ASSERT_OK((*running)->Save(State(), {}));
    const auto save = [&](const PaperAccountState& state) {
        auto saved = (*running)->Save(state, {});
        // The drop may be noticed only by the statement.
        return saved || (*running)->Lost() ? saved
                                           : (*running)->Save(state, {});
    };
    Drop();
    ASSERT_OK(Open(wait));  // fails to start, and is gone
    auto later = State();
    later.balances["USD"] = D("1");
    ASSERT_OK(save(later));
    // One that did open it, but only after which the other saved, is refused.
    Drop();
    auto late = Open(wait);
    ASSERT_OK(late);
    later.balances["USD"] = D("2");
    ASSERT_OK(save(later));
    EXPECT_FALSE((*late)->Save(State(), {}));
    EXPECT_TRUE((*late)->Lost());
    late->reset();
    running->reset();
    auto last = Open(wait);
    ASSERT_OK(last);
    EXPECT_EQ((*last)->Resumed()->balances.at("USD"), D("2"));
}

// As a run opens it: linked with the first save, and what goes with the
// account written only while it is the run's.
TEST_F(PaperAccountStoreTest, OpenedFromTheConfiguration) {
    config::LoadOptions load;
    load.getenv = [&](const std::string& key) -> std::optional<std::string> {
        return key == "KESTREL_DATABASE_PASSWORD"
                   ? std::optional(options.password)
                   : std::nullopt;
    };
    const std::string port =
        options.port ? "port=" + std::to_string(*options.port) + "\n" : "";
    const auto cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nmode='paper'\nsymbols=['BTC/USD']\n[database]\ndbname='" +
            options.dbname + "'\nhost='" + options.host + "'\nuser='" +
            options.user + "'\n" + port + "[paper]\naccount='" + name + "'\n",
        load);
    ASSERT_OK(cfg);
    const auto run_id = StartRun();
    auto account = OpenPaperAccount(*cfg, name, {"breakout"});
    ASSERT_OK(account);
    account->link_run(run_id);
    EXPECT_FALSE(LinkedTo(run_id));
    ASSERT_OK(account->store->Save(State(), {}));
    EXPECT_TRUE(LinkedTo(run_id));
    ASSERT_OK(account->state->Save("k", "1"));
    ASSERT_OK(
        database->Query("UPDATE paper_accounts SET owner = 'other' "
                        "WHERE name = $1",
                        {name}));
    ASSERT_OK(account->store->Keep());
    EXPECT_FALSE(account->state->Save("k", "2"));
    account->store.reset();
    ASSERT_OK(
        database->Query("DELETE FROM strategy_state WHERE key = $1",
                        {"account/" + LinkedTo(run_id).value_or("") + "/k"}));
}

// A real process, really killed: it buys on the paper venue with the account
// in the database, says so and goes on until SIGKILL.
TEST_F(PaperAccountStoreTest, SurvivesKillMinusNine) {
    const auto run_id = StartRun();
    int ready[2];
    ASSERT_EQ(pipe(ready), 0);
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        // No gtest and no destructors here: only a kill ends it well.
        auto store = Open();
        auto market = Nr4();
        PaperTradingVenue venue(market, {}, [market] { return market->now; });
        venue.SetRunId(run_id);
        if (!store ||
            !venue.UseAccount(
                std::shared_ptr<trading::PaperAccountStore>(std::move(*store)),
                nullptr)) {
            _exit(1);
        }
        venue.OnQuote(market->Quote("100", "101"));
        if (!venue.PlaceOrder(VenueFixture::Order(Side::kBuy, "1.5")) ||
            write(ready[1], "x", 1) != 1) {
            _exit(1);
        }
        for (;;) {
            pause();
        }
    }
    close(ready[1]);
    char said = 0;
    EXPECT_EQ(read(ready[0], &said, 1), 1);
    close(ready[0]);
    EXPECT_FALSE(Open());  // the child has it
    kill(child, SIGKILL);
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    EXPECT_TRUE(WIFSIGNALED(status));

    auto store = Open(db::PaperAccountStore::kLockWait);
    ASSERT_OK(store);
    ASSERT_TRUE((*store)->Resumed());
    const auto saved = *(*store)->Resumed();
    EXPECT_EQ(CountFills(run_id), 1u);
    auto market = Nr4();
    PaperTradingVenue venue(market, {}, [market] { return market->now; });
    ASSERT_OK(venue.UseAccount(
        std::shared_ptr<trading::PaperAccountStore>(std::move(*store)),
        &saved));
    const auto position = venue.GetPositions().value().at(0);
    EXPECT_EQ(position.quantity, D("1.5"));
    EXPECT_EQ(position.average_price, D("101.06"));
    venue.SetRunId(run_id);
    venue.OnQuote(market->Quote("100", "101"));
    ASSERT_OK(venue.PlaceOrder(VenueFixture::Order(Side::kSell, "1.5")));
    EXPECT_EQ(CountFills(run_id), 2u);  // its ID is not the first's again
}

}  // namespace
