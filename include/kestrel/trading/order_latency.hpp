#pragma once

#include <chrono>
#include <cstddef>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/types/latency.hpp"
#include "kestrel/types/time.hpp"

namespace kestrel::trading {

inline constexpr std::string_view kOrderAckMetric = "order_ack";
inline constexpr std::string_view kCancelAckMetric = "cancel_ack";
inline constexpr std::string_view kFillVisibilityMetric = "fill_visibility";
inline constexpr std::string_view kClockSkewMetric = "clock_skew";

// Thread-safe order-side latency and clock-skew statistics per metric.
// Summarize() reports the whole run (since the last Summarize(true) or Reset),
// and TakeWindow() reports and clears the samples since the last TakeWindow()
// for periodic database rollups in `order_latency`. Samples are signed
// milliseconds: clock_skew (venue_time - local_time) and fill_visibility
// (poll_time - fill_time) may be negative without clamping.
class OrderLatencyStats {
   public:
    explicit OrderLatencyStats(std::size_t max_samples = 4096);

    void Record(std::string_view metric, std::chrono::microseconds elapsed,
                bool ok);
    void RecordOffset(std::string_view metric,
                      types::Timestamp::duration delta);
    void RecordMs(std::string_view metric, double ms, bool ok = true);

    std::vector<types::OrderLatency> Summarize(bool reset = false);
    std::vector<types::OrderLatency> TakeWindow();
    void Reset();

   private:
    struct Series {
        std::vector<double> samples;  // ring buffer once full
        std::size_t next = 0;
        types::OrderLatency totals;
    };

    using SeriesMap = std::map<std::string, Series, std::less<>>;

    void Add(SeriesMap& map, std::string_view metric, double ms, bool ok) const;
    static std::vector<types::OrderLatency> Report(const SeriesMap& map);

    const std::size_t mMaxSamples;
    std::mutex mMutex;
    SeriesMap mSeries;
    SeriesMap mWindow;
};

// Logs one info line per order-side metric (and nothing when empty).
void LogOrderLatency(const std::vector<types::OrderLatency>& summary);

}  // namespace kestrel::trading
