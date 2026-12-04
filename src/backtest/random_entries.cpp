#include "kestrel/backtest/random_entries.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>

namespace kestrel::backtest {

using types::Decimal;
using types::ErrorCategory;

RandomEntries::RandomEntries(double probability, std::uint64_t seed,
                             std::uint64_t run)
    : mCoin(std::isnan(probability) ? 0.0
                                    : std::clamp(probability, 0.0, 1.0)) {
    std::seed_seq seq{static_cast<std::uint32_t>(seed),
                      static_cast<std::uint32_t>(seed >> 32U),
                      static_cast<std::uint32_t>(run),
                      static_cast<std::uint32_t>(run >> 32U)};
    mRng.seed(seq);
}

bool RandomEntries::Enter(const types::Symbol&, bool) {
    const bool enter = mCoin(mRng);
    mEntries += enter ? 1 : 0;
    return enter;
}

std::size_t CountEntries(std::span<const types::Fill> fills) {
    std::map<types::Symbol, Decimal> held;
    std::size_t entries = 0;
    for (const auto& fill : fills) {
        Decimal& net = held[fill.symbol];
        const bool was_flat = net.IsZero();
        net = fill.side == types::Side::kBuy ? net + fill.quantity
                                             : net - fill.quantity;
        entries += was_flat && !net.IsZero() ? 1 : 0;
    }
    return entries;
}

RunOutcome OutcomeOf(const BacktestSummary& summary, std::size_t entries) {
    return {.return_fraction = summary.return_fraction,
            .max_drawdown_fraction = summary.max_drawdown_fraction,
            .entries = entries,
            .closing_fills = summary.closing_fills,
            .winning_fills = summary.winning_fills};
}

namespace {

// The `percent`th percentile of `sorted` (ascending, not empty), linearly
// interpolated between the nearest values.
Decimal Percentile(const std::vector<Decimal>& sorted, std::int64_t percent) {
    const auto last = static_cast<std::int64_t>(sorted.size()) - 1;
    const std::int64_t position = percent * last;  // in hundredths
    const auto index = static_cast<std::size_t>(position / 100);
    const std::int64_t part = position % 100;
    if (part == 0) {
        return sorted[index];
    }
    const Decimal& low = sorted[index];
    const Decimal& high = sorted[index + 1];
    return low + (high - low) * Decimal(part, 2);
}

}  // namespace

RandomBaseline CompareToRandom(const RunOutcome& real,
                               std::vector<RunOutcome> runs,
                               double probability) {
    RandomBaseline out;
    out.probability = probability;
    out.runs = std::move(runs);
    if (out.runs.empty()) {
        return out;
    }
    std::vector<Decimal> returns;
    std::vector<Decimal> drawdowns;
    double beaten = 0;
    double entries = 0;
    for (const auto& run : out.runs) {
        returns.push_back(run.return_fraction);
        drawdowns.push_back(run.max_drawdown_fraction);
        if (real.return_fraction > run.return_fraction) {
            beaten += 1;
        } else if (real.return_fraction == run.return_fraction) {
            beaten += 0.5;
        }
        entries += static_cast<double>(run.entries);
        out.runs_without_entries += run.entries == 0 ? 1 : 0;
    }
    const auto n = static_cast<double>(out.runs.size());
    out.real_rank = beaten / n;
    out.mean_entries = entries / n;
    std::ranges::sort(returns);
    std::ranges::sort(drawdowns);
    out.median_return = Percentile(returns, 50);
    out.low_return = Percentile(returns, 5);
    out.high_return = Percentile(returns, 95);
    out.median_drawdown = Percentile(drawdowns, 50);
    return out;
}

types::Result<RandomBaseline> RunRandomBaseline(
    const std::shared_ptr<ReplayDataSource>& data, const StrategyMaker& make,
    const BacktestOptions& options, const RunOutcome& real,
    double probability, std::size_t runs, std::uint64_t seed) {
    if (runs == 0) {
        return types::MakeError(ErrorCategory::kInvalidArgument,
                                "random entries: no runs asked for");
    }
    if (!(probability > 0.0 && probability <= 1.0)) {
        return types::MakeError(
            ErrorCategory::kInvalidArgument,
            "random entries: the chance of an entry must be in (0, 1]");
    }
    std::vector<RunOutcome> outcomes;
    outcomes.reserve(runs);
    for (std::size_t run = 0; run < runs; ++run) {
        auto strategy = make();
        if (!strategy) {
            return std::unexpected(strategy.error());
        }
        RandomEntries coin(probability, seed, run);
        if (!(*strategy)->SetEntryOverride(&coin)) {
            return types::MakeError(
                ErrorCategory::kUnsupported,
                std::string((*strategy)->Name()) +
                    " has no random-entry mode");
        }
        auto result = RunBacktest(data, std::move(*strategy), options);
        if (!result) {
            return std::unexpected(result.error());
        }
        if (!result->summary) {
            return std::unexpected(result->summary.error());
        }
        outcomes.push_back(
            OutcomeOf(*result->summary, CountEntries(result->fills)));
    }
    return CompareToRandom(real, std::move(outcomes), probability);
}

}  // namespace kestrel::backtest
