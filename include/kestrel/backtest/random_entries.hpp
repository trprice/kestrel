#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <random>
#include <span>
#include <vector>

#include "kestrel/backtest/backtest.hpp"
#include "kestrel/strategy/strategy.hpp"
#include "kestrel/types/decimal.hpp"
#include "kestrel/types/error.hpp"

namespace kestrel::backtest {

// A random-entry baseline (backtest --random-entries): the strategy is run
// again N times with its entry signal replaced by a coin flip, keeping its
// filters, exits, sizing and side, and the real run is ranked among those
// runs. It asks whether the entry adds anything beyond the exits, the filters
// and the market's drift. The coin's chance is the real run's rate: its
// entry signals over the bars where it could have entered, so the random
// runs enter about as often per bar they are flat, though, holding for
// different lengths, not exactly as many times.

// Passes the strategy's own signal through unchanged, counting the bars it
// was asked about and the signals among them, for the coin's chance.
class EntryCounter final : public strategy::EntryOverride {
   public:
    bool Enter(const types::Symbol&, bool signal) override {
        ++mEligible;
        mSignals += signal ? 1 : 0;
        return signal;
    }
    std::size_t Eligible() const { return mEligible; }
    std::size_t Signals() const { return mSignals; }
    // Signals over eligible bars; zero when none were eligible.
    double Rate() const {
        return mEligible == 0 ? 0.0
                              : static_cast<double>(mSignals) /
                                    static_cast<double>(mEligible);
    }

   private:
    std::size_t mEligible = 0;
    std::size_t mSignals = 0;
};

// Enters with `probability` at each bar asked about, whatever the signal.
// The same probability, seed and run give the same answers. Entries() counts
// the true answers, which need not all become positions.
class RandomEntries final : public strategy::EntryOverride {
   public:
    RandomEntries(double probability, std::uint64_t seed, std::uint64_t run);
    bool Enter(const types::Symbol&, bool signal) override;
    std::size_t Entries() const { return mEntries; }

   private:
    std::mt19937_64 mRng;
    std::bernoulli_distribution mCoin;
    std::size_t mEntries = 0;
};

// What a run is compared on.
struct RunOutcome {
    types::Decimal return_fraction;
    types::Decimal max_drawdown_fraction;
    std::size_t entries = 0;  // positions opened (CountEntries)
    std::size_t closing_fills = 0;
    std::size_t winning_fills = 0;
};

// Positions opened by `fills` (in time order): fills that take a symbol's net
// filled quantity from zero to non-zero. A signal can come to no entry (an
// order refused, or one due at the next open whose signal goes), so this, not
// the signals, is what the runs are compared on. It goes by the fills'
// quantities, not the holding, so it assumes fees in the quote asset: were
// a fee taken in the base asset and the exit to sell only what was left
// (a buy of 0.5 sold as 0.495), the net would stay above zero and the next
// entry would not be counted.
std::size_t CountEntries(std::span<const types::Fill> fills);

RunOutcome OutcomeOf(const BacktestSummary& summary, std::size_t entries);

// The random runs and where the real run falls among them. Fractions as in
// BacktestSummary (0.01 is 1%).
struct RandomBaseline {
    double probability = 0;
    std::vector<RunOutcome> runs;  // in run order
    // The share of the random runs whose return the real one beats, ties
    // counting half: 0.95 means it beat 95% of them.
    double real_rank = 0;
    types::Decimal median_return;
    types::Decimal low_return;   // the 5th percentile
    types::Decimal high_return;  // the 95th percentile
    types::Decimal median_drawdown;
    double mean_entries = 0;
    std::size_t runs_without_entries = 0;
};

// Ranks `real` among `runs` (at least one): see RandomBaseline. Percentiles
// interpolate between the nearest runs.
RandomBaseline CompareToRandom(const RunOutcome& real,
                               std::vector<RunOutcome> runs,
                               double probability);

using StrategyMaker =
    std::function<types::Result<std::unique_ptr<strategy::Strategy>>()>;

// Runs `runs` backtests over `data` with `options`, each of a fresh strategy
// from `make` entering by RandomEntries(probability, seed, run index), and
// compares them with `real`. kUnsupported for a strategy without an entry
// override (Strategy::SetEntryOverride); kInvalidArgument for no runs or a
// probability outside (0, 1]; otherwise the first error of `make`, a run, or
// a run's summary.
types::Result<RandomBaseline> RunRandomBaseline(
    const std::shared_ptr<ReplayDataSource>& data, const StrategyMaker& make,
    const BacktestOptions& options, const RunOutcome& real,
    double probability, std::size_t runs, std::uint64_t seed);

}  // namespace kestrel::backtest
