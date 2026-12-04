#include "kestrel/backtest/random_entries.hpp"

#include "kestrel/strategy/ma_crossover.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using backtest::BacktestOptions;
using backtest::CompareToRandom;
using backtest::EntryCounter;
using backtest::RandomEntries;
using backtest::ReplayDataSource;
using backtest::RunBacktest;
using backtest::RunOutcome;
using backtest::RunRandomBaseline;
using kestrel::testing::D;
using types::ErrorCategory;
using types::Timeframe;

constexpr const char* kSymbol = "BTC/USD";

types::Timestamp Hour(int h) {
    return types::FromEpochSeconds(std::int64_t{h} * 3600);
}

// Hourly bars, each at one price; the index in `closes` is the hour.
std::shared_ptr<ReplayDataSource> Data(const std::vector<const char*>& closes) {
    std::vector<types::Bar> bars;
    for (std::size_t i = 0; i < closes.size(); ++i) {
        types::Bar bar;
        bar.open_time = Hour(static_cast<int>(i));
        bar.open = bar.high = bar.low = bar.close = D(closes[i]);
        bars.push_back(bar);
    }
    auto data = std::make_shared<ReplayDataSource>();
    data->AddBars(kSymbol, Timeframe::kH1, bars);
    data->SetSymbolInfo({kSymbol, D("0.01"), D("0.00000001"), D("0.0001"), {}});
    return data;
}

std::unique_ptr<strategy::Strategy> Sma() {
    strategy::MaCrossoverParams p;
    p.symbol = kSymbol;
    p.timeframe = Timeframe::kH1;
    p.fast_period = 2;
    p.slow_period = 3;
    p.quantity = D("0.5");
    return std::make_unique<strategy::MaCrossover>(p);
}

// Hours 0-3 are warmup. Fast crosses above slow when hour 5 closes at 20
// (bought at hour 6's open, 20), and back below when hour 7 closes at 5 (a
// sale on the last close, which does not fill).
const std::vector<const char*> kCloses = {"10", "10", "10", "10",
                                          "10", "20", "20", "5"};

BacktestOptions Options() {
    BacktestOptions o;
    o.start = Hour(4);
    o.end = Hour(8);
    o.paper.slippage = D("0");
    o.paper.maker_fee_rate = D("0");
    o.paper.taker_fee_rate = D("0");
    o.equity_interval = std::chrono::milliseconds::zero();
    return o;
}

RunOutcome Returning(const char* fraction, std::size_t entries = 1) {
    RunOutcome out;
    out.return_fraction = D(fraction);
    out.max_drawdown_fraction = D("0.1");
    out.entries = entries;
    return out;
}

TEST(RandomEntriesTest, ComparesTheRealRunWithTheRandomOnes) {
    std::vector<RunOutcome> runs;
    for (const char* r : {"0.05", "-0.02", "0.01", "0.03", "0.00"}) {
        runs.push_back(Returning(r, 2));
    }
    const auto b = CompareToRandom(Returning("0.03", 3), runs, 0.25);
    EXPECT_EQ(b.runs.size(), 5u);
    EXPECT_DOUBLE_EQ(b.probability, 0.25);
    // Beats -0.02, 0.00 and 0.01, ties 0.03: 3.5 of 5.
    EXPECT_DOUBLE_EQ(b.real_rank, 0.7);
    EXPECT_EQ(b.median_return, D("0.01"));
    // Sorted -0.02, 0.00, 0.01, 0.03, 0.05: the 5th percentile is a fifth of
    // the way from -0.02 to 0.00, the 95th four fifths from 0.03 to 0.05.
    EXPECT_EQ(b.low_return, D("-0.016"));
    EXPECT_EQ(b.high_return, D("0.046"));
    EXPECT_EQ(b.median_drawdown, D("0.1"));
    EXPECT_DOUBLE_EQ(b.mean_entries, 2.0);
}

TEST(RandomEntriesTest, AnEvenNumberOfRunsTakesTheMiddleTwosMean) {
    std::vector<RunOutcome> runs = {Returning("0.01"), Returning("0.02"),
                                    Returning("0.04"), Returning("0.03")};
    const auto b = CompareToRandom(Returning("0.05"), runs, 0.5);
    EXPECT_EQ(b.median_return, D("0.025"));
    EXPECT_DOUBLE_EQ(b.real_rank, 1.0);
}

types::Fill FillOf(const char* symbol, types::Side side, const char* qty) {
    types::Fill fill;
    fill.symbol = symbol;
    fill.side = side;
    fill.quantity = D(qty);
    fill.price = D("10");
    return fill;
}

TEST(RandomEntriesTest, CountsThePositionsOpened) {
    using types::Side;
    const std::vector<types::Fill> fills = {
        FillOf("A", Side::kBuy, "0.2"),   // opens A
        FillOf("A", Side::kBuy, "0.3"),   // the same entry, partly filled
        FillOf("B", Side::kBuy, "1"),     // opens B
        FillOf("A", Side::kSell, "0.5"),  // A flat
        FillOf("A", Side::kBuy, "0.1"),   // opens A again
        FillOf("B", Side::kSell, "1"),
    };
    EXPECT_EQ(backtest::CountEntries(fills), 3u);
    EXPECT_EQ(backtest::CountEntries({}), 0u);
}

TEST(RandomEntriesTest, CountsTheRandomRunsWithoutAnEntry) {
    const auto b = CompareToRandom(
        Returning("0.01"), {Returning("0", 0), Returning("0.02", 2)}, 0.1);
    EXPECT_EQ(b.runs_without_entries, 1u);
    EXPECT_DOUBLE_EQ(b.mean_entries, 1.0);
}

TEST(RandomEntriesTest, TheSameSeedAndRunGiveTheSameCoin) {
    RandomEntries a(0.5, 7, 3);
    RandomEntries b(0.5, 7, 3);
    RandomEntries other(0.5, 7, 4);
    std::size_t differ = 0;
    for (int i = 0; i < 64; ++i) {
        const bool x = a.Enter(kSymbol, false);
        EXPECT_EQ(x, b.Enter(kSymbol, true));
        differ += x != other.Enter(kSymbol, false) ? 1 : 0;
    }
    EXPECT_EQ(a.Entries(), b.Entries());
    EXPECT_GT(a.Entries(), 0u);
    EXPECT_LT(a.Entries(), 64u);
    EXPECT_GT(differ, 0u);  // another run, another sequence

    RandomEntries always(1.0, 1, 0);
    for (int i = 0; i < 8; ++i) {
        EXPECT_TRUE(always.Enter(kSymbol, false));
    }
}

TEST(RandomEntriesTest, TheCounterLeavesTheRunUnchanged) {
    auto plain = RunBacktest(Data(kCloses), Sma(), Options());
    ASSERT_OK(plain);

    EntryCounter counter;
    auto strategy = Sma();
    ASSERT_TRUE(strategy->SetEntryOverride(&counter));
    auto counted = RunBacktest(Data(kCloses), std::move(strategy), Options());
    ASSERT_OK(counted);

    ASSERT_EQ(counted->fills.size(), plain->fills.size());
    for (std::size_t i = 0; i < plain->fills.size(); ++i) {
        EXPECT_EQ(counted->fills[i].price, plain->fills[i].price);
        EXPECT_EQ(counted->fills[i].time, plain->fills[i].time);
    }
    // Flat at hours 4 and 5 (the cross); long from hour 6's open.
    EXPECT_EQ(counter.Eligible(), 2u);
    EXPECT_EQ(counter.Signals(), 1u);
    EXPECT_DOUBLE_EQ(counter.Rate(), 0.5);
}

TEST(RandomEntriesTest, RunsTheStrategyWithRandomEntries) {
    // kCloses, with hour 5 opening at 10 and rising to its close of 20.
    auto data = Data(kCloses);
    std::vector<types::Bar> bars = data->Series(kSymbol, Timeframe::kH1);
    bars[5].open = bars[5].low = D("10");
    data->AddBars(kSymbol, Timeframe::kH1, bars);
    auto real = RunBacktest(data, Sma(), Options());
    ASSERT_OK(real);
    ASSERT_OK(real->summary);
    // Bought 0.5 at 20, worth 5 at the end: -7.5 of 10000.
    const auto real_outcome = backtest::OutcomeOf(*real->summary, 1);
    EXPECT_EQ(real_outcome.return_fraction, D("-0.00075"));

    // Always entering: on hour 4's close, bought at hour 5's open (10), and
    // still held at the end (the cross down at hour 7's close does not
    // fill): -2.5 of 10000.
    auto b = RunRandomBaseline(
        data, [] { return types::Result<std::unique_ptr<strategy::Strategy>>(
                       Sma()); },
        Options(), real_outcome, 1.0, 3, 1);
    ASSERT_OK(b);
    ASSERT_EQ(b->runs.size(), 3u);
    for (const auto& run : b->runs) {
        EXPECT_EQ(run.return_fraction, D("-0.00025"));
        EXPECT_EQ(run.entries, 1u);
    }
    EXPECT_EQ(b->median_return, D("-0.00025"));
    EXPECT_DOUBLE_EQ(b->real_rank, 0.0);
}

class NoOverride : public strategy::Strategy {
   public:
    std::string_view Name() const override { return "plain"; }
    strategy::Requirements Needs() const override {
        strategy::Requirements needs;
        needs.symbols = {kSymbol};
        needs.bar_timeframes = {Timeframe::kH1};
        return needs;
    }
};

TEST(RandomEntriesTest, RefusesAStrategyWithoutAnEntryOverride) {
    auto b = RunRandomBaseline(
        Data(kCloses),
        [] {
            return types::Result<std::unique_ptr<strategy::Strategy>>(
                std::make_unique<NoOverride>());
        },
        Options(), Returning("0"), 0.5, 2, 1);
    ASSERT_FALSE(b);
    EXPECT_EQ(b.error().category, ErrorCategory::kUnsupported);
}

TEST(RandomEntriesTest, RefusesNoRunsOrAChanceOutsideOneToZero) {
    const auto make = [] {
        return types::Result<std::unique_ptr<strategy::Strategy>>(Sma());
    };
    for (const auto& [runs, chance] :
         std::vector<std::pair<std::size_t, double>>{
             {0, 0.5}, {2, 0.0}, {2, 1.5}, {2, -0.1}}) {
        auto b = RunRandomBaseline(Data(kCloses), make, Options(),
                                   Returning("0"), chance, runs, 1);
        ASSERT_FALSE(b);
        EXPECT_EQ(b.error().category, ErrorCategory::kInvalidArgument);
    }
}

}  // namespace
