#include "kestrel/trading/order_latency.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace kestrel::trading {

namespace {

// Nearest-rank percentile of a sorted, non-empty vector.
double Percentile(const std::vector<double>& sorted, double fraction) {
    const auto rank = static_cast<std::size_t>(
        std::ceil(fraction * static_cast<double>(sorted.size())));
    return sorted[std::clamp<std::size_t>(rank, 1, sorted.size()) - 1];
}

}  // namespace

OrderLatencyStats::OrderLatencyStats(std::size_t max_samples)
    : mMaxSamples(std::max<std::size_t>(max_samples, 1)) {}

void OrderLatencyStats::Add(SeriesMap& map, std::string_view metric, double ms,
                            bool ok) const {
    auto it = map.find(metric);
    if (it == map.end()) {
        it = map.emplace(std::string(metric), Series{}).first;
    }
    Series& series = it->second;
    types::OrderLatency& totals = series.totals;
    if (totals.count == 0) {
        totals.min_ms = ms;
        totals.max_ms = ms;
    } else {
        totals.min_ms = std::min(totals.min_ms, ms);
        totals.max_ms = std::max(totals.max_ms, ms);
    }
    ++totals.count;
    if (!ok) {
        ++totals.errors;
    }
    if (series.samples.size() < mMaxSamples) {
        series.samples.push_back(ms);
    } else {
        series.samples[series.next] = ms;
        series.next = (series.next + 1) % mMaxSamples;
    }
}

void OrderLatencyStats::Record(std::string_view metric,
                               std::chrono::microseconds elapsed, bool ok) {
    RecordMs(metric, std::chrono::duration<double, std::milli>(elapsed).count(),
             ok);
}

void OrderLatencyStats::RecordOffset(std::string_view metric,
                                     types::Timestamp::duration delta) {
    RecordMs(metric, std::chrono::duration<double, std::milli>(delta).count(),
             /*ok=*/true);
}

void OrderLatencyStats::RecordMs(std::string_view metric, double ms, bool ok) {
    if (!std::isfinite(ms)) {
        return;
    }
    std::lock_guard lock(mMutex);
    Add(mSeries, metric, ms, ok);
    Add(mWindow, metric, ms, ok);
}

std::vector<types::OrderLatency> OrderLatencyStats::Report(
    const SeriesMap& map) {
    std::vector<types::OrderLatency> out;
    for (const auto& [metric, series] : map) {
        if (series.totals.count == 0) {
            continue;
        }
        types::OrderLatency row = series.totals;
        row.metric = metric;
        std::vector<double> sorted = series.samples;
        std::ranges::sort(sorted);
        row.p50_ms = Percentile(sorted, 0.50);
        row.p95_ms = Percentile(sorted, 0.95);
        row.p99_ms = Percentile(sorted, 0.99);
        out.push_back(std::move(row));
    }
    return out;
}

std::vector<types::OrderLatency> OrderLatencyStats::Summarize(bool reset) {
    std::lock_guard lock(mMutex);
    auto out = Report(mSeries);
    if (reset) {
        mSeries.clear();
    }
    return out;
}

std::vector<types::OrderLatency> OrderLatencyStats::TakeWindow() {
    std::lock_guard lock(mMutex);
    auto out = Report(mWindow);
    mWindow.clear();
    return out;
}

void OrderLatencyStats::Reset() {
    std::lock_guard lock(mMutex);
    mSeries.clear();
    mWindow.clear();
}

void LogOrderLatency(const std::vector<types::OrderLatency>& summary) {
    for (const auto& row : summary) {
        spdlog::info(
            "order latency {}: {} calls, {} errors, ms min {:.0f} p50 {:.0f} "
            "p95 {:.0f} p99 {:.0f} max {:.0f}",
            row.metric, row.count, row.errors, row.min_ms, row.p50_ms,
            row.p95_ms, row.p99_ms, row.max_ms);
    }
}

}  // namespace kestrel::trading
