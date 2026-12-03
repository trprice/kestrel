#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "kestrel/data/data_source.hpp"
#include "kestrel/data/kraken_quote_stream.hpp"

namespace kestrel::data {

// Tracks Kraken v2 "ohlc" snapshots and updates per symbol and emits each
// completed candle once: either as soon as a newer interval's update arrives,
// or via FlushDue() once `open_time + bar_length + flush_grace` passes on an
// open connection without a trade in the new interval.
//
// Kraken sends no candle for an interval without trades, where its REST OHLC
// has a zero-volume bar at the previous close. The tracker emits that bar too,
// once the interval is over (by FlushDue's deadline, or when an update for a
// later interval shows it was skipped), but only for intervals after the last
// candle it holds from the current connection: a gap inside a snapshot or
// across a disconnect may be history it never received, and is left for the
// runner to backfill from REST.
//
// Pre-start candles (`open_time + bar_length <= started_at`) are not emitted,
// so initial snapshots never replay warmup history, but the newest one is the
// reference for a quiet first interval. OnDisconnect() drops the forming
// candle and the reference (so a truncated pre-disconnect candle cannot
// masquerade as a completed bar, and no quiet bars are made up for the
// outage) while keeping `mLastEmitted` across the subscription's lifetime.
class KrakenOhlcTracker {
   public:
    KrakenOhlcTracker(
        std::vector<types::Symbol> symbols, types::Timeframe timeframe,
        int interval_minutes, types::Timestamp started_at,
        std::chrono::milliseconds flush_grace = std::chrono::seconds(5));

    std::vector<std::pair<types::Symbol, types::Bar>> Apply(
        const nlohmann::json& message);

    std::vector<std::pair<types::Symbol, types::Bar>> FlushDue(
        types::Timestamp now);

    std::optional<types::Timestamp> EarliestFlushDeadline() const;

    void OnDisconnect();

   private:
    std::unordered_set<types::Symbol> mSubscribed;
    int mIntervalMinutes;
    std::chrono::milliseconds mBarLength;
    types::Timestamp mStartedAt;
    std::chrono::milliseconds mFlushGrace;
    // Emits `bar` unless it is pre-start or already out, and makes it the
    // reference for the next interval either way.
    void Finish(const types::Symbol& symbol, const types::Bar& bar,
                std::vector<std::pair<types::Symbol, types::Bar>>& out);
    // Emits zero-volume bars at the reference's close for the intervals after
    // it that begin before `before` and, given `now`, are past their flush
    // deadline.
    void FillQuietIntervals(
        const types::Symbol& symbol, types::Timestamp before,
        std::optional<types::Timestamp> now,
        std::vector<std::pair<types::Symbol, types::Bar>>& out);

    std::unordered_map<types::Symbol, types::Bar> mPending;  // forming
    // The last finished bar (delivered, made up for a quiet interval, or a
    // pre-start candle), from the current connection.
    std::unordered_map<types::Symbol, types::Bar> mRef;
    std::unordered_map<types::Symbol, types::Timestamp> mLastEmitted;
};

// WebSocket subscription to Kraken's public v2 "ohlc" channel for one
// timeframe. Reconnects automatically (IXWebSocket backoff plus a 60 s silence
// watchdog) and resubscribes with `snapshot: true` on every connect.
class KrakenBarStream final : public Subscription {
   public:
    using Clock = std::function<types::Timestamp()>;

    KrakenBarStream(
        std::string url, std::vector<std::string> ws_symbols,
        std::vector<types::Symbol> symbols, types::Timeframe timeframe,
        int interval_minutes, BarCallback callback,
        std::chrono::milliseconds silence_timeout = std::chrono::seconds(60),
        std::chrono::milliseconds flush_grace = std::chrono::seconds(5),
        std::unique_ptr<KrakenQuoteSocket> socket = nullptr,
        Clock clock = types::Now);
    ~KrakenBarStream() override;

    void Start();
    void Stop() override;
    std::uint64_t ReconnectCount() const noexcept override;

   private:
    class Impl;
    std::shared_ptr<Impl> mImpl;
};

}  // namespace kestrel::data
