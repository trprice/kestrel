#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/backtest/backtest.hpp"
#include "kestrel/config/configuration.hpp"
#include "kestrel/strategy/strategy.hpp"
#include "kestrel/types/decimal.hpp"
#include "kestrel/types/error.hpp"
#include "kestrel/types/market_hours.hpp"
#include "kestrel/types/time.hpp"

namespace kestrel::backtest {

// Parameter sweeps (`backtest --sweep key=v1,v2,...`) and rolling walk-forward
// evaluation (`--walk-forward <train>:<test>`). Market data is loaded once for
// the union of all candidates' Requirements and replayed per combination,
// ranking candidates on `end_equity - hold_equity` (`vs hold`).

inline constexpr std::size_t kMaxSweepCandidates = 10'000;
inline constexpr std::size_t kMaxWalkForwardFolds = 10'000;

struct SweepValue {
    std::string value;  // StrategyParams text ("5,10,20" for [5,10,20])
    std::string label;  // table display ("[5,10,20]" for arrays, else `value`)
    bool operator==(const SweepValue&) const = default;
};

struct SweepAxis {
    std::string key;
    std::vector<SweepValue> values;
};

struct SweepCandidate {
    std::size_t index = 0;            // 0-based grid order
    std::vector<std::string> labels;  // one per axis, in axis order
    std::string description;          // "k1=v1, k2=v2"
    config::StrategyParams params;    // base params overlaid with this combo
};

struct SweepGrid {
    std::vector<std::string> keys;
    std::vector<SweepCandidate> candidates;
};

// Parses "key=v1,v2,...". Array-valued strategy parameters (such as
// trend_ensemble's `lookbacks`) may be bracketed:
// "lookbacks=[5,10,20],[20,55]". Fails with kInvalidArgument on missing '=',
// empty or whitespace keys/values, malformed brackets, trailing commas, or
// duplicate values on the same axis.
types::Result<SweepAxis> ParseSweepSpec(std::string_view spec);

// Expands repeatable --sweep specs into their row-major Cartesian product laid
// over `base_params`. Fails with kInvalidArgument when `specs` is empty,
// repeats a key, or exceeds kMaxSweepCandidates combinations.
types::Result<SweepGrid> BuildSweepGrid(
    std::span<const std::string> specs,
    const config::StrategyParams& base_params = {});

using StrategyParamsMaker =
    std::function<types::Result<std::unique_ptr<strategy::Strategy>>(
        const config::StrategyParams&)>;

// Union of `all` for a single LoadReplayData call: symbols and bar_timeframes
// in first-seen order (plus `fill_timeframe` when given), max(warmup_bars), and
// any(quotes).
strategy::Requirements MergeRequirements(
    std::span<const strategy::Requirements> all,
    std::optional<types::Timeframe> fill_timeframe = std::nullopt);

struct ValidatedSweepGrid {
    std::vector<strategy::Requirements> candidate_needs;
    strategy::Requirements merged_needs;
};

// Instantiates every candidate in `grid` up front and checks its timeframes and
// fill options before any market data is loaded.
types::Result<ValidatedSweepGrid> ValidateSweepGrid(
    const SweepGrid& grid, const StrategyParamsMaker& make,
    std::optional<types::Timeframe> fill_timeframe = std::nullopt,
    std::chrono::milliseconds fill_delay = std::chrono::milliseconds::zero(),
    bool fill_at_close = false, const types::MarketHours* hours = nullptr);

// Re-checks fill options once `hours` is known from the DataSource.
types::Result<void> CheckSweepFillOptions(
    const SweepGrid& grid,
    std::span<const strategy::Requirements> candidate_needs,
    std::optional<types::Timeframe> fill_timeframe,
    std::chrono::milliseconds fill_delay, bool fill_at_close,
    const types::MarketHours* hours);

struct SweepRun {
    std::size_t index = 0;  // index in SweepGrid::candidates
    std::size_t bars_replayed = 0;
    std::size_t quotes_replayed = 0;
    BacktestSummary summary;
    types::Decimal vs_hold;  // summary.end_equity - summary.hold_equity
};

// Strict weak ordering ranking `a` ahead of `b`. When `shared_quote` is true
// (every run shares a non-empty quote_asset), compares (vs_hold DESC,
// fills > 0 DESC, max_drawdown_fraction ASC, max_drawdown ASC, index ASC);
// otherwise compares (ExcessReturnOverHold DESC, fills > 0 DESC,
// max_drawdown_fraction ASC, index ASC).
bool BetterSweepRun(const SweepRun& a, const SweepRun& b,
                    bool shared_quote = true);

// Indices 0..runs.size()-1 ordered best-first by BetterSweepRun.
std::vector<std::size_t> RankSweepRuns(std::span<const SweepRun> runs);

struct SweepResult {
    SweepGrid grid;
    types::Timestamp start;
    types::Timestamp end;
    std::vector<SweepRun> runs;       // in grid order
    std::vector<std::size_t> ranked;  // indices into `runs`, best first
    std::size_t best_index = 0;
};

// Replays `data` once per candidate in `grid` over [options.start, options.end)
// with equity curve sampling turned off. Fails on an empty grid, a range that
// replays nothing (kNotFound), or if any candidate fails to build, replay, or
// summarize.
types::Result<SweepResult> RunSweep(
    const std::shared_ptr<ReplayDataSource>& data, SweepGrid grid,
    const StrategyParamsMaker& make, const BacktestOptions& options);

// Parses a positive fixed duration in s, m, h, d or w (e.g. "1d", "7d", "30d",
// "4h"). Calendar months ("1M") are refused.
types::Result<std::chrono::milliseconds> ParseSweepDuration(
    std::string_view text);

struct WalkForwardSpec {
    std::chrono::milliseconds train{0};
    std::chrono::milliseconds test{0};
    std::string train_label;
    std::string test_label;
};

// Parses "<train>:<test>" (e.g. "1d:1d", "7d:1d", "4h:1h").
types::Result<WalkForwardSpec> ParseWalkForwardSpec(std::string_view text);

struct WalkForwardFold {
    types::Timestamp train_start;
    types::Timestamp train_end;
    types::Timestamp test_start;
    types::Timestamp test_end;
};

// Rolling folds over [from, to) advancing by `spec.test`: train on
// [t, t + train), test on [t + train, t + train + test). Fails with
// kInvalidArgument when [from, to) is shorter than one train + test window or
// exceeds kMaxWalkForwardFolds folds.
types::Result<std::vector<WalkForwardFold>> BuildWalkForwardFolds(
    types::Timestamp from, types::Timestamp to, const WalkForwardSpec& spec);

struct WalkForwardFoldResult {
    std::size_t number = 0;  // 1-based, counting the folds skipped
    WalkForwardFold fold;
    std::vector<SweepRun> train_runs;
    std::size_t chosen_index = 0;
    SweepRun test_run;
};

struct WalkForwardAggregate {
    std::string quote_asset;  // empty when test folds used mixed quote assets
    types::Timestamp test_start;
    types::Timestamp test_end;
    std::size_t folds = 0;
    std::size_t positive_vs_hold_folds = 0;
    types::Decimal vs_hold;
    types::Decimal net_pnl;
    types::Decimal compounded_return_fraction;
    types::Decimal worst_drawdown;
    types::Decimal worst_drawdown_fraction;
    std::size_t fills = 0;
    std::size_t buys = 0;
    std::size_t sells = 0;
    std::size_t maker_fills = 0;
    std::size_t taker_fills = 0;
    types::Decimal volume;
    types::Decimal fees;
    std::size_t closing_fills = 0;
    std::size_t winning_fills = 0;
    std::vector<Markout> markouts;
};

WalkForwardAggregate AggregateWalkForward(
    std::span<const WalkForwardFoldResult> folds);

// A fold left out because its train or test window replayed nothing: a
// weekend or a holiday on a market that closes.
struct SkippedFold {
    std::size_t number = 0;  // 1-based
    WalkForwardFold fold;
    bool train_empty = false;  // else the test window was empty
};

struct WalkForwardResult {
    SweepGrid grid;
    WalkForwardSpec spec;
    types::Timestamp requested_from;
    types::Timestamp requested_to;
    std::vector<WalkForwardFoldResult> folds;  // the folds run, in order
    std::vector<SkippedFold> skipped;
    WalkForwardAggregate out_of_sample;
};

// Tunes `grid` on each fold's train window, selects the best candidate by
// BetterSweepRun, evaluates it out-of-sample on the fold's test window
// (reusing `data`, whose earlier bars warm up each window), and aggregates the
// test runs. Each window is a backtest of its own, starting flat with
// `options.paper`'s balances. A fold whose train or test window replays
// nothing is skipped (SkippedFold); kNotFound if every fold is.
types::Result<WalkForwardResult> RunWalkForward(
    const std::shared_ptr<ReplayDataSource>& data, SweepGrid grid,
    const WalkForwardSpec& spec, const StrategyParamsMaker& make,
    const BacktestOptions& options);

void FormatSweepReport(std::ostream& out, std::string_view strategy_name,
                       const SweepResult& result);

void FormatWalkForwardReport(std::ostream& out, std::string_view strategy_name,
                             const WalkForwardResult& result);

}  // namespace kestrel::backtest
