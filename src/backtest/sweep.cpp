#include "kestrel/backtest/sweep.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <limits>
#include <numeric>
#include <ostream>
#include <set>
#include <utility>

namespace kestrel::backtest {

using types::Decimal;
using types::ErrorCategory;
using types::MakeError;
using types::Rounding;

namespace {

constexpr int kScale = 8;
constexpr std::int64_t kMaxDurationMs = 100LL * 366 * 86'400'000;

struct MarkoutColumn {
    const char* header = "";
    std::optional<std::chrono::milliseconds> horizon;
};

constexpr std::array<MarkoutColumn, 6> kMarkoutColumns{{
    {"0s", std::chrono::milliseconds(0)},
    {"1s", std::chrono::seconds(1)},
    {"10s", std::chrono::seconds(10)},
    {"1m", std::chrono::minutes(1)},
    {"5m", std::chrono::minutes(5)},
    {"end", std::nullopt},
}};

std::string_view Trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

bool HasSpace(std::string_view s) {
    for (const char ch : s) {
        if (std::isspace(static_cast<unsigned char>(ch))) {
            return true;
        }
    }
    return false;
}

std::unexpected<types::Error> WithContext(types::Error error,
                                          std::string_view context) {
    error.message = std::string(context) + ": " + error.message;
    return std::unexpected(std::move(error));
}

Decimal Fraction(const Decimal& part, const Decimal& whole) {
    return whole.Sign() > 0
               ? Decimal::Divide(part, whole, kScale, Rounding::kNearest)
               : Decimal();
}

Decimal ExcessReturnOverHold(const SweepRun& run) {
    if (run.summary.start_equity.Sign() > 0) {
        return Decimal::Divide(run.vs_hold, run.summary.start_equity, kScale,
                               Rounding::kNearest);
    }
    return run.summary.return_fraction;
}

std::string Amount(const Decimal& d) {
    const Decimal rounded =
        d.Scale() > kScale ? d.Rescale(kScale, Rounding::kNearest) : d;
    return rounded.Normalized().ToString();
}

std::string Signed(const Decimal& d) {
    return (d.Sign() > 0 ? "+" : "") + Amount(d);
}

std::string Percent(const Decimal& fraction) {
    const Decimal pct =
        (fraction * Decimal(100, 0)).Rescale(2, Rounding::kNearest);
    return (pct.Sign() > 0 ? "+" : "") + pct.ToString() + "%";
}

std::string WinRateCell(std::size_t winning, std::size_t closing) {
    if (closing == 0) {
        return "-";
    }
    return std::to_string(winning * 100 / closing) + "%";
}

std::string CompactTimestamp(types::Timestamp t) {
    std::string iso = types::FormatIso8601(t);
    if (t == std::chrono::floor<std::chrono::days>(t) && iso.size() >= 10) {
        return iso.substr(0, 10);
    }
    if (t == std::chrono::floor<std::chrono::seconds>(t) &&
        iso.ends_with(".000Z")) {
        return iso.substr(0, iso.size() - 5) + "Z";
    }
    return iso;
}

std::string WindowLabel(types::Timestamp start, types::Timestamp end) {
    return CompactTimestamp(start) + ".." + CompactTimestamp(end);
}

std::string DurationLabel(std::string_view label,
                          std::chrono::milliseconds d) {
    return label.empty() ? std::to_string(d.count()) + "ms"
                         : std::string(label);
}

bool HasAnyMarkoutFills(std::span<const Markout> markouts) {
    return std::ranges::any_of(
        markouts, [](const Markout& m) { return m.fills > 0; });
}

std::string FormatMarkoutCell(
    std::span<const Markout> markouts,
    std::optional<std::chrono::milliseconds> horizon) {
    for (const Markout& m : markouts) {
        if (m.horizon == horizon) {
            if (m.fills == 0) {
                return "-";
            }
            const Decimal bps = m.bps.Rescale(2, Rounding::kNearest);
            return (bps.Sign() > 0 ? "+" : "") + bps.ToString();
        }
    }
    return "-";
}

struct Column {
    std::string header;
    bool right_align = true;
};

void WriteTable(std::ostream& out, std::span<const Column> cols,
                std::span<const std::vector<std::string>> rows) {
    if (cols.empty()) {
        return;
    }
    std::vector<std::size_t> widths(cols.size(), 0);
    for (std::size_t c = 0; c < cols.size(); ++c) {
        widths[c] = cols[c].header.size();
    }
    for (const auto& row : rows) {
        for (std::size_t c = 0; c < cols.size() && c < row.size(); ++c) {
            widths[c] = std::max(widths[c], row[c].size());
        }
    }
    const auto write_line = [&](std::span<const std::string> cells) {
        out << "  ";
        for (std::size_t c = 0; c < cols.size(); ++c) {
            if (c > 0) {
                out << "  ";
            }
            const std::string_view cell =
                c < cells.size() ? std::string_view(cells[c]) : "";
            const std::size_t pad = widths[c] - cell.size();
            if (cols[c].right_align) {
                out << std::string(pad, ' ') << cell;
            } else if (c + 1 == cols.size()) {
                out << cell;
            } else {
                out << cell << std::string(pad, ' ');
            }
        }
        out << '\n';
    };
    std::vector<std::string> header_cells;
    header_cells.reserve(cols.size());
    for (const Column& col : cols) {
        header_cells.push_back(col.header);
    }
    write_line(header_cells);
    for (const auto& row : rows) {
        write_line(row);
    }
}

types::Result<SweepValue> ParseSweepItem(std::string_view key,
                                         std::string_view raw) {
    if (raw.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "empty value in sweep '" + std::string(key) + "'");
    }
    if (raw.front() == '[') {
        if (raw.back() != ']') {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "malformed array value '" + std::string(raw) +
                                 "' in sweep '" + std::string(key) + "'");
        }
        const std::string_view inner = Trim(raw.substr(1, raw.size() - 2));
        if (inner.empty()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "empty array '[]' in sweep '" + std::string(key) +
                                 "'");
        }
        std::string joined;
        std::size_t pos = 0;
        while (pos <= inner.size()) {
            const std::size_t comma =
                std::min(inner.find(',', pos), inner.size());
            const std::string_view elem = Trim(inner.substr(pos, comma - pos));
            if (elem.empty() || HasSpace(elem) ||
                elem.find('[') != std::string_view::npos ||
                elem.find(']') != std::string_view::npos) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "invalid array element in sweep '" +
                                     std::string(key) + "'");
            }
            if (!joined.empty()) {
                joined.push_back(',');
            }
            joined.append(elem);
            if (comma == inner.size()) {
                break;
            }
            pos = comma + 1;
            if (pos == inner.size()) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "trailing comma in array in sweep '" +
                                     std::string(key) + "'");
            }
        }
        SweepValue out;
        out.value = std::move(joined);
        out.label = "[" + out.value + "]";
        return out;
    }
    if (raw.find('[') != std::string_view::npos ||
        raw.find(']') != std::string_view::npos || HasSpace(raw)) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "invalid value '" + std::string(raw) + "' in sweep '" +
                             std::string(key) + "'");
    }
    return SweepValue{std::string(raw), std::string(raw)};
}

// One candidate's backtest; nullopt when the window replayed nothing.
types::Result<std::optional<SweepRun>> RunOneCandidate(
    const std::shared_ptr<ReplayDataSource>& data,
    const SweepCandidate& candidate, const StrategyParamsMaker& make,
    const BacktestOptions& options, std::string_view context_prefix) {
    auto strategy = make(candidate.params);
    if (!strategy) {
        if (strategy.error().category == ErrorCategory::kNotFound) {
            return std::unexpected(strategy.error());
        }
        return WithContext(std::move(strategy.error()),
                           std::string(context_prefix) + candidate.description);
    }
    auto result = RunBacktest(data, std::move(*strategy), options);
    if (!result) {
        return WithContext(std::move(result.error()),
                           std::string(context_prefix) + candidate.description);
    }
    if (result->bars_replayed + result->fill_bars_replayed +
            result->quotes_replayed ==
        0) {
        return std::optional<SweepRun>();
    }
    if (!result->summary) {
        return WithContext(std::move(result->summary.error()),
                           std::string(context_prefix) + candidate.description);
    }
    SweepRun run;
    run.index = candidate.index;
    run.bars_replayed = result->bars_replayed;
    run.quotes_replayed = result->quotes_replayed;
    run.vs_hold = result->summary->end_equity - result->summary->hold_equity;
    run.summary = std::move(*result->summary);
    return run;
}

}  // namespace

types::Result<SweepAxis> ParseSweepSpec(std::string_view spec) {
    const std::size_t eq = spec.find('=');
    if (eq == std::string_view::npos) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "sweep '" + std::string(spec) +
                             "' must be key=v1,v2,...");
    }
    const std::string_view raw_key = spec.substr(0, eq);
    const std::string_view key = Trim(raw_key);
    if (key.empty() || HasSpace(raw_key)) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "sweep parameter name '" + std::string(raw_key) +
                             "' is invalid");
    }
    const std::string_view rhs = spec.substr(eq + 1);
    if (Trim(rhs).empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "sweep '" + std::string(key) + "' has no values");
    }

    SweepAxis axis;
    axis.key = std::string(key);

    std::size_t pos = 0;
    while (pos <= rhs.size()) {
        std::size_t i = pos;
        int depth = 0;
        while (i < rhs.size()) {
            if (rhs[i] == '[') {
                if (depth > 0) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "nested '[' in sweep '" + axis.key + "'");
                }
                ++depth;
            } else if (rhs[i] == ']') {
                if (depth == 0) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "unmatched ']' in sweep '" + axis.key +
                                         "'");
                }
                --depth;
            } else if (rhs[i] == ',' && depth == 0) {
                break;
            }
            ++i;
        }
        if (depth != 0) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "unclosed '[' in sweep '" + axis.key + "'");
        }
        auto item = ParseSweepItem(key, Trim(rhs.substr(pos, i - pos)));
        if (!item) {
            return std::unexpected(item.error());
        }
        if (std::ranges::any_of(axis.values, [&](const SweepValue& existing) {
                return existing.value == item->value;
            })) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "duplicate value '" + item->label +
                                 "' in sweep '" + axis.key + "'");
        }
        axis.values.push_back(std::move(*item));
        if (i == rhs.size()) {
            break;
        }
        pos = i + 1;
        if (pos == rhs.size()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "trailing comma in sweep '" + axis.key + "'");
        }
    }
    return axis;
}

types::Result<SweepGrid> BuildSweepGrid(
    std::span<const std::string> specs,
    const config::StrategyParams& base_params) {
    if (specs.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "no --sweep parameters given");
    }
    std::vector<SweepAxis> axes;
    axes.reserve(specs.size());
    std::set<std::string> seen_keys;
    std::size_t total = 1;
    for (const std::string& spec : specs) {
        auto axis = ParseSweepSpec(spec);
        if (!axis) {
            return std::unexpected(axis.error());
        }
        if (!seen_keys.insert(axis->key).second) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "duplicate --sweep parameter '" + axis->key + "'");
        }
        if (axis->values.size() > kMaxSweepCandidates / total) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "sweep grid exceeds " +
                                 std::to_string(kMaxSweepCandidates) +
                                 " combinations");
        }
        total *= axis->values.size();
        axes.push_back(std::move(*axis));
    }

    SweepGrid grid;
    grid.keys.reserve(axes.size());
    for (const SweepAxis& axis : axes) {
        grid.keys.push_back(axis.key);
    }
    grid.candidates.reserve(total);

    std::vector<std::size_t> cursor(axes.size(), 0);
    for (std::size_t idx = 0; idx < total; ++idx) {
        SweepCandidate cand;
        cand.index = idx;
        cand.params = base_params;
        cand.labels.reserve(axes.size());
        for (std::size_t a = 0; a < axes.size(); ++a) {
            const SweepValue& v = axes[a].values[cursor[a]];
            cand.params[axes[a].key] = v.value;
            cand.labels.push_back(v.label);
            if (a > 0) {
                cand.description += ", ";
            }
            cand.description += axes[a].key + "=" + v.label;
        }
        grid.candidates.push_back(std::move(cand));

        for (std::size_t a = axes.size(); a > 0; --a) {
            const std::size_t pos = a - 1;
            if (++cursor[pos] < axes[pos].values.size()) {
                break;
            }
            cursor[pos] = 0;
        }
    }
    return grid;
}

strategy::Requirements MergeRequirements(
    std::span<const strategy::Requirements> all,
    std::optional<types::Timeframe> fill_timeframe) {
    strategy::Requirements merged;
    for (const strategy::Requirements& needs : all) {
        for (const types::Symbol& sym : needs.symbols) {
            if (std::ranges::find(merged.symbols, sym) ==
                merged.symbols.end()) {
                merged.symbols.push_back(sym);
            }
        }
        for (const types::Timeframe tf : needs.bar_timeframes) {
            if (std::ranges::find(merged.bar_timeframes, tf) ==
                merged.bar_timeframes.end()) {
                merged.bar_timeframes.push_back(tf);
            }
        }
        merged.quotes = merged.quotes || needs.quotes;
        merged.warmup_bars = std::max(merged.warmup_bars, needs.warmup_bars);
    }
    if (fill_timeframe &&
        std::ranges::find(merged.bar_timeframes, *fill_timeframe) ==
            merged.bar_timeframes.end()) {
        merged.bar_timeframes.push_back(*fill_timeframe);
    }
    return merged;
}

types::Result<void> CheckSweepFillOptions(
    const SweepGrid& grid,
    std::span<const strategy::Requirements> candidate_needs,
    std::optional<types::Timeframe> fill_timeframe,
    std::chrono::milliseconds fill_delay, bool fill_at_close,
    const types::MarketHours* hours) {
    if (candidate_needs.size() != grid.candidates.size()) {
        return MakeError(
            ErrorCategory::kInvalidArgument,
            "candidate requirements count does not match sweep grid");
    }
    for (std::size_t i = 0; i < grid.candidates.size(); ++i) {
        const strategy::Requirements& needs = candidate_needs[i];
        if (auto ok = CheckFillOptions(needs, fill_timeframe, fill_delay,
                                       fill_at_close, hours);
            !ok) {
            return WithContext(std::move(ok.error()),
                               grid.candidates[i].description);
        }
    }
    return {};
}

types::Result<ValidatedSweepGrid> ValidateSweepGrid(
    const SweepGrid& grid, const StrategyParamsMaker& make,
    std::optional<types::Timeframe> fill_timeframe,
    std::chrono::milliseconds fill_delay, bool fill_at_close,
    const types::MarketHours* hours) {
    if (grid.candidates.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "sweep grid has no candidates");
    }
    ValidatedSweepGrid out;
    out.candidate_needs.reserve(grid.candidates.size());
    for (const SweepCandidate& candidate : grid.candidates) {
        auto strategy = make(candidate.params);
        if (!strategy) {
            if (strategy.error().category == ErrorCategory::kNotFound) {
                return std::unexpected(strategy.error());
            }
            return WithContext(std::move(strategy.error()),
                               candidate.description);
        }
        strategy::Requirements needs = (*strategy)->Needs();
        for (const types::Timeframe tf : needs.bar_timeframes) {
            if (!types::FixedDuration(tf)) {
                return WithContext(
                    MakeError(ErrorCategory::kUnsupported,
                              "backtests cannot replay calendar timeframe " +
                                  std::string(types::ToString(tf)))
                        .error(),
                    candidate.description);
            }
        }
        if (auto ok = CheckFillOptions(needs, fill_timeframe, fill_delay,
                                       fill_at_close, hours);
            !ok) {
            return WithContext(std::move(ok.error()), candidate.description);
        }
        out.candidate_needs.push_back(std::move(needs));
    }
    out.merged_needs = MergeRequirements(out.candidate_needs, fill_timeframe);
    return out;
}

bool BetterSweepRun(const SweepRun& a, const SweepRun& b, bool shared_quote) {
    if (shared_quote) {
        if (a.vs_hold != b.vs_hold) {
            return a.vs_hold > b.vs_hold;
        }
    } else {
        const Decimal excess_a = ExcessReturnOverHold(a);
        const Decimal excess_b = ExcessReturnOverHold(b);
        if (excess_a != excess_b) {
            return excess_a > excess_b;
        }
    }
    const bool active_a = a.summary.fills > 0;
    const bool active_b = b.summary.fills > 0;
    if (active_a != active_b) {
        return active_a;
    }
    if (a.summary.max_drawdown_fraction != b.summary.max_drawdown_fraction) {
        return a.summary.max_drawdown_fraction <
               b.summary.max_drawdown_fraction;
    }
    if (shared_quote && a.summary.max_drawdown != b.summary.max_drawdown) {
        return a.summary.max_drawdown < b.summary.max_drawdown;
    }
    return a.index < b.index;
}

std::vector<std::size_t> RankSweepRuns(std::span<const SweepRun> runs) {
    std::vector<std::size_t> order(runs.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    if (runs.empty()) {
        return order;
    }
    const std::string& first_quote = runs.front().summary.quote_asset;
    const bool shared_quote =
        !first_quote.empty() &&
        std::ranges::all_of(runs, [&](const SweepRun& r) {
            return r.summary.quote_asset == first_quote;
        });
    std::ranges::sort(order, [&](std::size_t i, std::size_t j) {
        return BetterSweepRun(runs[i], runs[j], shared_quote);
    });
    return order;
}

types::Result<SweepResult> RunSweep(
    const std::shared_ptr<ReplayDataSource>& data, SweepGrid grid,
    const StrategyParamsMaker& make, const BacktestOptions& options) {
    if (grid.candidates.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "sweep grid has no candidates");
    }
    if (options.end <= options.start) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "the end of a backtest must be after its start");
    }
    BacktestOptions run_options = options;
    run_options.equity_interval = std::chrono::milliseconds::zero();

    SweepResult out;
    out.start = run_options.start;
    out.end = run_options.end;
    out.runs.reserve(grid.candidates.size());
    for (const SweepCandidate& candidate : grid.candidates) {
        auto run = RunOneCandidate(data, candidate, make, run_options, "");
        if (!run) {
            return std::unexpected(run.error());
        }
        if (!*run) {
            return MakeError(ErrorCategory::kNotFound,
                             candidate.description + ": nothing was replayed "
                                 "from " + types::FormatIso8601(out.start) +
                                 " to " + types::FormatIso8601(out.end));
        }
        out.runs.push_back(std::move(**run));
    }
    out.ranked = RankSweepRuns(out.runs);
    out.best_index = out.ranked.front();
    out.grid = std::move(grid);
    return out;
}

types::Result<std::chrono::milliseconds> ParseSweepDuration(
    std::string_view text) {
    if (text.size() < 2 || HasSpace(text)) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "invalid duration '" + std::string(text) +
                             "' (expected <N>s, <N>m, <N>h, <N>d or <N>w)");
    }
    const char unit = text.back();
    std::int64_t unit_ms = 0;
    switch (unit) {
        case 's':
            unit_ms = 1'000LL;
            break;
        case 'm':
            unit_ms = 60'000LL;
            break;
        case 'h':
            unit_ms = 3'600'000LL;
            break;
        case 'd':
            unit_ms = 86'400'000LL;
            break;
        case 'w':
            unit_ms = 7LL * 86'400'000LL;
            break;
        case 'M':
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "'" + std::string(text) +
                    "' has no fixed length; use days such as 30d");
        default:
            return MakeError(ErrorCategory::kInvalidArgument,
                             "invalid duration '" + std::string(text) +
                                 "' (expected <N>s, <N>m, <N>h, <N>d or <N>w)");
    }
    const std::string_view digits = text.substr(0, text.size() - 1);
    std::int64_t count = 0;
    const auto [end, ec] =
        std::from_chars(digits.data(), digits.data() + digits.size(), count);
    if (ec != std::errc() || end != digits.data() + digits.size() ||
        count <= 0) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "invalid duration '" + std::string(text) +
                             "' (count must be a positive whole number)");
    }
    if (count > kMaxDurationMs / unit_ms) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "duration '" + std::string(text) + "' is too large");
    }
    return std::chrono::milliseconds(count * unit_ms);
}

types::Result<WalkForwardSpec> ParseWalkForwardSpec(std::string_view text) {
    const std::size_t colon = text.find(':');
    if (colon == std::string_view::npos ||
        text.find(':', colon + 1) != std::string_view::npos) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "walk-forward '" + std::string(text) +
                             "' must be <train>:<test> (such as 1d:1d or "
                             "7d:1d)");
    }
    const std::string_view train_str = text.substr(0, colon);
    const std::string_view test_str = text.substr(colon + 1);
    auto train = ParseSweepDuration(train_str);
    if (!train) {
        return WithContext(std::move(train.error()), "train window");
    }
    auto test = ParseSweepDuration(test_str);
    if (!test) {
        return WithContext(std::move(test.error()), "test window");
    }
    return WalkForwardSpec{*train, *test, std::string(train_str),
                           std::string(test_str)};
}

types::Result<std::vector<WalkForwardFold>> BuildWalkForwardFolds(
    types::Timestamp from, types::Timestamp to, const WalkForwardSpec& spec) {
    if (to <= from) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "the end of a backtest must be after its start");
    }
    if (spec.train <= std::chrono::milliseconds::zero() ||
        spec.test <= std::chrono::milliseconds::zero()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "walk-forward train and test windows must be "
                         "positive");
    }
    const auto span = to - from;
    if (span < spec.train || span - spec.train < spec.test) {
        return MakeError(
            ErrorCategory::kInvalidArgument,
            "the backtest range is shorter than one train + test window (" +
                DurationLabel(spec.train_label, spec.train) + " + " +
                DurationLabel(spec.test_label, spec.test) + ")");
    }
    const auto fold_count = (span - spec.train) / spec.test;
    if (fold_count > static_cast<std::int64_t>(kMaxWalkForwardFolds)) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "walk-forward exceeds " +
                             std::to_string(kMaxWalkForwardFolds) + " folds");
    }
    std::vector<WalkForwardFold> folds;
    folds.reserve(static_cast<std::size_t>(fold_count));
    for (types::Timestamp train_start = from;; train_start += spec.test) {
        if (to - train_start < spec.train) {
            break;
        }
        const types::Timestamp train_end = train_start + spec.train;
        if (to - train_end < spec.test) {
            break;
        }
        const types::Timestamp test_end = train_end + spec.test;
        folds.push_back({train_start, train_end, train_end, test_end});
    }
    return folds;
}

WalkForwardAggregate AggregateWalkForward(
    std::span<const WalkForwardFoldResult> folds) {
    WalkForwardAggregate agg;
    agg.folds = folds.size();
    if (folds.empty()) {
        return agg;
    }
    agg.test_start = folds.front().fold.test_start;
    agg.test_end = folds.back().fold.test_end;

    const std::string& first_quote = folds.front().test_run.summary.quote_asset;
    const bool shared_quote =
        !first_quote.empty() &&
        std::ranges::all_of(folds, [&](const WalkForwardFoldResult& f) {
            return f.test_run.summary.quote_asset == first_quote;
        });
    if (shared_quote) {
        agg.quote_asset = first_quote;
        agg.markouts.reserve(kMarkoutColumns.size());
        for (const MarkoutColumn& col : kMarkoutColumns) {
            Markout m;
            m.horizon = col.horizon;
            agg.markouts.push_back(m);
        }
    }

    Decimal factor(1, 0);
    for (const WalkForwardFoldResult& fold : folds) {
        const SweepRun& test = fold.test_run;
        const BacktestSummary& s = test.summary;
        if (test.vs_hold.Sign() > 0) {
            ++agg.positive_vs_hold_folds;
        }
        const Decimal fold_factor =
            std::max(Decimal(), Decimal(1, 0) + s.return_fraction);
        factor = factor * fold_factor;
        if (factor.Scale() > 12) {
            factor = factor.Rescale(12, Rounding::kNearest);
        }
        if (s.max_drawdown_fraction > agg.worst_drawdown_fraction) {
            agg.worst_drawdown_fraction = s.max_drawdown_fraction;
        }
        agg.fills += s.fills;
        agg.buys += s.buys;
        agg.sells += s.sells;
        agg.maker_fills += s.maker_fills;
        agg.taker_fills += s.taker_fills;
        agg.closing_fills += s.closing_fills;
        agg.winning_fills += s.winning_fills;

        if (shared_quote) {
            agg.vs_hold += test.vs_hold;
            agg.net_pnl += s.end_equity - s.start_equity;
            if (s.max_drawdown > agg.worst_drawdown) {
                agg.worst_drawdown = s.max_drawdown;
            }
            agg.volume += s.volume;
            agg.fees += s.fees;
            for (const Markout& m : s.markouts) {
                for (Markout& dst : agg.markouts) {
                    if (dst.horizon == m.horizon) {
                        dst.fills += m.fills;
                        dst.pnl += m.pnl;
                        dst.volume += m.volume;
                        break;
                    }
                }
            }
        }
    }
    agg.compounded_return_fraction = factor - Decimal(1, 0);
    if (agg.compounded_return_fraction.Scale() > kScale) {
        agg.compounded_return_fraction =
            agg.compounded_return_fraction.Rescale(kScale, Rounding::kNearest);
    }
    for (Markout& m : agg.markouts) {
        m.bps = Fraction(m.pnl * Decimal::FromInt(10000), m.volume)
                    .Rescale(2, Rounding::kNearest);
    }
    return agg;
}

types::Result<WalkForwardResult> RunWalkForward(
    const std::shared_ptr<ReplayDataSource>& data, SweepGrid grid,
    const WalkForwardSpec& spec, const StrategyParamsMaker& make,
    const BacktestOptions& options) {
    if (grid.candidates.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "sweep grid has no candidates");
    }
    auto windows = BuildWalkForwardFolds(options.start, options.end, spec);
    if (!windows) {
        return std::unexpected(windows.error());
    }

    WalkForwardResult out;
    out.spec = spec;
    out.requested_from = options.start;
    out.requested_to = options.end;
    out.folds.reserve(windows->size());

    BacktestOptions fold_opts = options;
    fold_opts.equity_interval = std::chrono::milliseconds::zero();

    for (std::size_t f = 0; f < windows->size(); ++f) {
        const WalkForwardFold& w = (*windows)[f];
        const std::string train_ctx = "fold " + std::to_string(f + 1) +
                                      " train (" +
                                      WindowLabel(w.train_start, w.train_end) +
                                      "), ";
        fold_opts.start = w.train_start;
        fold_opts.end = w.train_end;

        WalkForwardFoldResult fold_res;
        fold_res.number = f + 1;
        fold_res.fold = w;
        fold_res.train_runs.reserve(grid.candidates.size());
        bool train_empty = false;
        for (const SweepCandidate& candidate : grid.candidates) {
            auto run =
                RunOneCandidate(data, candidate, make, fold_opts, train_ctx);
            if (!run) {
                return std::unexpected(run.error());
            }
            if (!*run) {
                train_empty = true;
                break;
            }
            fold_res.train_runs.push_back(std::move(**run));
        }
        if (train_empty) {
            out.skipped.push_back({f + 1, w, true});
            continue;
        }
        const auto ranked = RankSweepRuns(fold_res.train_runs);
        fold_res.chosen_index = ranked.front();

        fold_opts.start = w.test_start;
        fold_opts.end = w.test_end;
        const std::string test_ctx =
            "fold " + std::to_string(f + 1) + " test (" +
            WindowLabel(w.test_start, w.test_end) + "), ";
        auto test_run = RunOneCandidate(
            data, grid.candidates[fold_res.chosen_index], make, fold_opts,
            test_ctx);
        if (!test_run) {
            return std::unexpected(test_run.error());
        }
        if (!*test_run) {
            out.skipped.push_back({f + 1, w, false});
            continue;
        }
        fold_res.test_run = std::move(**test_run);
        out.folds.push_back(std::move(fold_res));
    }
    if (out.folds.empty()) {
        return MakeError(ErrorCategory::kNotFound,
                         "every walk-forward fold had a train or test window "
                         "with nothing to replay");
    }

    out.out_of_sample = AggregateWalkForward(out.folds);
    out.grid = std::move(grid);
    return out;
}

void FormatSweepReport(std::ostream& out, std::string_view strategy_name,
                       const SweepResult& result) {
    if (result.runs.empty()) {
        return;
    }
    const std::string& first_quote = result.runs.front().summary.quote_asset;
    const bool shared_quote =
        std::ranges::all_of(result.runs, [&](const SweepRun& r) {
            return r.summary.quote_asset == first_quote;
        });
    const Decimal& first_start = result.runs.front().summary.start_equity;
    const Decimal& first_hold = result.runs.front().summary.hold_equity;
    const bool shared_bases =
        shared_quote && !first_quote.empty() &&
        std::ranges::all_of(result.runs, [&](const SweepRun& r) {
            return r.summary.start_equity == first_start &&
                   r.summary.hold_equity == first_hold;
        });
    const bool show_markouts =
        std::ranges::any_of(result.runs, [](const SweepRun& r) {
            return HasAnyMarkoutFills(r.summary.markouts);
        });

    out << "sweep " << strategy_name << " (" << result.runs.size()
        << (result.runs.size() == 1 ? " run" : " runs");
    if (shared_quote && !first_quote.empty()) {
        out << ", " << first_quote;
    }
    out << "), " << types::FormatIso8601(result.start) << " to "
        << types::FormatIso8601(result.end) << '\n';

    if (shared_bases || show_markouts) {
        out << "  ";
        if (shared_bases) {
            out << "start equity " << Amount(first_start) << ", hold start "
                << Amount(first_hold);
            if (show_markouts) {
                out << "; ";
            }
        }
        if (show_markouts) {
            out << "markouts in bps against the mid, fees not included";
        }
        out << '\n';
    }

    std::vector<Column> cols;
    cols.reserve(result.grid.keys.size() + 14);
    for (const std::string& key : result.grid.keys) {
        cols.push_back({key, /*right_align=*/false});
    }
    if (!shared_quote) {
        cols.push_back({"quote", /*right_align=*/false});
    }
    cols.push_back({"end equity", true});
    cols.push_back({"return", true});
    cols.push_back({"vs hold", true});
    cols.push_back({"max dd", true});
    cols.push_back({"fills", true});
    cols.push_back({"win", true});
    cols.push_back({"fees", true});
    if (show_markouts) {
        for (const MarkoutColumn& mc : kMarkoutColumns) {
            cols.push_back({mc.header, true});
        }
    }

    std::vector<std::vector<std::string>> rows;
    rows.reserve(result.runs.size());
    for (const SweepRun& run : result.runs) {
        const SweepCandidate& cand = result.grid.candidates[run.index];
        const BacktestSummary& s = run.summary;
        std::vector<std::string> row;
        row.reserve(cols.size());
        for (const std::string& label : cand.labels) {
            row.push_back(label);
        }
        if (!shared_quote) {
            row.push_back(s.quote_asset);
        }
        row.push_back(Amount(s.end_equity));
        row.push_back(Percent(s.return_fraction));
        row.push_back(Signed(run.vs_hold));
        row.push_back(Percent(-s.max_drawdown_fraction));
        row.push_back(std::to_string(s.fills));
        row.push_back(WinRateCell(s.winning_fills, s.closing_fills));
        row.push_back(Amount(s.fees));
        if (show_markouts) {
            for (const MarkoutColumn& mc : kMarkoutColumns) {
                row.push_back(FormatMarkoutCell(s.markouts, mc.horizon));
            }
        }
        rows.push_back(std::move(row));
    }
    WriteTable(out, cols, rows);

    const SweepRun& best = result.runs[result.best_index];
    const SweepCandidate& best_cand = result.grid.candidates[best.index];
    out << "  best (vs hold): " << best_cand.description << " ("
        << Signed(best.vs_hold);
    if (!best.summary.quote_asset.empty()) {
        out << ' ' << best.summary.quote_asset;
    }
    out << ", return " << Percent(best.summary.return_fraction) << ", max dd "
        << Percent(-best.summary.max_drawdown_fraction) << ")\n";
}

void FormatWalkForwardReport(std::ostream& out, std::string_view strategy_name,
                             const WalkForwardResult& result) {
    if (result.folds.empty()) {
        return;
    }
    const WalkForwardAggregate& oos = result.out_of_sample;
    const bool shared_quote = !oos.quote_asset.empty();
    const bool show_markouts =
        std::ranges::any_of(result.folds, [](const WalkForwardFoldResult& f) {
            return HasAnyMarkoutFills(f.test_run.summary.markouts);
        });

    // Skipped folds were walked too: a skipped last fold is no unused tail.
    types::Timestamp covered_start = result.folds.front().fold.train_start;
    types::Timestamp covered_end = result.folds.back().fold.test_end;
    for (const SkippedFold& skipped : result.skipped) {
        covered_start = std::min(covered_start, skipped.fold.train_start);
        covered_end = std::max(covered_end, skipped.fold.test_end);
    }

    out << "walk-forward " << strategy_name << " (" << result.folds.size()
        << (result.folds.size() == 1 ? " fold" : " folds");
    if (!result.skipped.empty()) {
        out << ", " << result.skipped.size() << " skipped";
    }
    out << ", train "
        << DurationLabel(result.spec.train_label, result.spec.train)
        << ", test " << DurationLabel(result.spec.test_label, result.spec.test)
        << ", " << result.grid.candidates.size()
        << (result.grid.candidates.size() == 1 ? " candidate" : " candidates");
    if (shared_quote) {
        out << ", " << oos.quote_asset;
    }
    out << "), " << types::FormatIso8601(covered_start) << " to "
        << types::FormatIso8601(covered_end);
    if (covered_end < result.requested_to) {
        out << " (unused tail to " << types::FormatIso8601(result.requested_to)
            << ')';
    }
    out << '\n';

    if (show_markouts) {
        out << "  markouts in bps against the mid, fees not included\n";
    }

    std::vector<Column> cols;
    cols.reserve(result.grid.keys.size() + 17);
    cols.push_back({"fold", true});
    cols.push_back({"train", false});
    cols.push_back({"test", false});
    for (const std::string& key : result.grid.keys) {
        cols.push_back({key, false});
    }
    if (!shared_quote) {
        cols.push_back({"quote", false});
    }
    cols.push_back({"train vs hold", true});
    cols.push_back({"test ret", true});
    cols.push_back({"test vs hold", true});
    cols.push_back({"max dd", true});
    cols.push_back({"fills", true});
    cols.push_back({"win", true});
    cols.push_back({"fees", true});
    if (show_markouts) {
        for (const MarkoutColumn& mc : kMarkoutColumns) {
            cols.push_back({mc.header, true});
        }
    }

    std::vector<std::vector<std::string>> rows;
    rows.reserve(result.folds.size());
    for (const WalkForwardFoldResult& f : result.folds) {
        const SweepCandidate& chosen = result.grid.candidates[f.chosen_index];
        const SweepRun& train_best = f.train_runs[f.chosen_index];
        const BacktestSummary& s = f.test_run.summary;

        std::vector<std::string> row;
        row.reserve(cols.size());
        row.push_back(std::to_string(f.number));
        row.push_back(WindowLabel(f.fold.train_start, f.fold.train_end));
        row.push_back(WindowLabel(f.fold.test_start, f.fold.test_end));
        for (const std::string& label : chosen.labels) {
            row.push_back(label);
        }
        if (!shared_quote) {
            row.push_back(s.quote_asset);
        }
        row.push_back(Signed(train_best.vs_hold));
        row.push_back(Percent(s.return_fraction));
        row.push_back(Signed(f.test_run.vs_hold));
        row.push_back(Percent(-s.max_drawdown_fraction));
        row.push_back(std::to_string(s.fills));
        row.push_back(WinRateCell(s.winning_fills, s.closing_fills));
        row.push_back(Amount(s.fees));
        if (show_markouts) {
            for (const MarkoutColumn& mc : kMarkoutColumns) {
                row.push_back(FormatMarkoutCell(s.markouts, mc.horizon));
            }
        }
        rows.push_back(std::move(row));
    }
    WriteTable(out, cols, rows);
    for (const SkippedFold& skipped : result.skipped) {
        const types::Timestamp start = skipped.train_empty
                                           ? skipped.fold.train_start
                                           : skipped.fold.test_start;
        const types::Timestamp end = skipped.train_empty
                                         ? skipped.fold.train_end
                                         : skipped.fold.test_end;
        out << "fold " << skipped.number << " skipped: nothing to replay in "
            << (skipped.train_empty ? "its train window " : "its test window ")
            << WindowLabel(start, end) << '\n';
    }

    out << "out-of-sample (" << oos.folds
        << (oos.folds == 1 ? " fold, " : " folds, ")
        << types::FormatIso8601(oos.test_start) << " to "
        << types::FormatIso8601(oos.test_end);
    if (shared_quote) {
        out << ", " << oos.quote_asset;
    }
    out << ")\n";

    if (shared_quote) {
        out << "  vs hold        " << Signed(oos.vs_hold) << " ("
            << oos.positive_vs_hold_folds << " of " << oos.folds
            << (oos.folds == 1 ? " fold > 0)\n" : " folds > 0)\n")
            << "  return         " << Percent(oos.compounded_return_fraction)
            << " compounded (" << Signed(oos.net_pnl) << " net)\n"
            << "  worst fold dd  " << Percent(-oos.worst_drawdown_fraction)
            << " (" << Signed(-oos.worst_drawdown) << ")\n";
    } else {
        out << "  positive       " << oos.positive_vs_hold_folds << " of "
            << oos.folds
            << (oos.folds == 1 ? " fold > hold\n" : " folds > hold\n")
            << "  return         " << Percent(oos.compounded_return_fraction)
            << " compounded\n"
            << "  worst fold dd  " << Percent(-oos.worst_drawdown_fraction)
            << '\n';
    }
    out << "  fills          " << oos.fills << " (" << oos.buys << " buy, "
        << oos.sells << " sell; " << oos.maker_fills << " maker, "
        << oos.taker_fills << " taker)\n"
        << "  closing fills  " << oos.closing_fills << ", "
        << oos.winning_fills << " won";
    if (oos.closing_fills > 0) {
        out << " (" << oos.winning_fills * 100 / oos.closing_fills << "%)";
    }
    out << '\n';
    if (shared_quote) {
        out << "  volume         " << Amount(oos.volume) << ", fees "
            << Amount(oos.fees) << '\n';
        if (HasAnyMarkoutFills(oos.markouts)) {
            out << "  markouts       ";
            for (std::size_t k = 0; k < kMarkoutColumns.size(); ++k) {
                if (k > 0) {
                    out << ", ";
                }
                out << kMarkoutColumns[k].header << ' '
                    << FormatMarkoutCell(oos.markouts,
                                         kMarkoutColumns[k].horizon);
            }
            out << " bps\n";
        }
    }
}

}  // namespace kestrel::backtest
