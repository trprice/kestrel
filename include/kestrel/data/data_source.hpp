#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/types/error.hpp"
#include "kestrel/types/market.hpp"
#include "kestrel/types/market_hours.hpp"
#include "kestrel/types/timeframe.hpp"

namespace kestrel::data {

// Handle for a live quote stream. Destroying it, or calling Stop(), closes the
// connection. Neither may be called from inside the quote callback (the
// callback runs on the thread that Stop() joins, which would deadlock).
class Subscription {
   public:
    virtual ~Subscription() = default;
    Subscription() = default;
    // An interface: implementations are held by pointer, never copied.
    Subscription(const Subscription&) = delete;
    Subscription& operator=(const Subscription&) = delete;
    virtual void Stop() = 0;
    // Reconnects after the initial connection (0 before the 2nd open).
    // Thread-safe.
    virtual std::uint64_t ReconnectCount() const noexcept { return 0; }
    // Underlying connection identity, so subscriptions sharing one WebSocket
    // (such as SchwabStreamer) are counted once. Thread-safe.
    virtual const void* StreamIdentity() const noexcept { return this; }
};

// THREADING: the callback is invoked from the WebSocket library's background
// thread, never from the thread that called StreamQuotes. It must be
// thread-safe, should return quickly, and must not throw. Quotes for
// different symbols are delivered serially, in arrival order.
using QuoteCallback = std::function<void(const types::Quote&)>;

// Called once per completed bar, never from the thread that called
// StreamBars, with the same rules as QuoteCallback. Calls never overlap and
// come in order, though a stream may make them from more than one background
// thread (Kraken's: its socket thread, and its watchdog when a bar is finished
// by the clock rather than by the next interval's first trade).
using BarCallback = std::function<void(const types::Symbol&, types::Timeframe,
                                       const types::Bar&)>;

class DataSource {
   public:
    virtual ~DataSource() = default;
    DataSource() = default;
    // An interface: implementations are held by pointer, never copied.
    DataSource(const DataSource&) = delete;
    DataSource& operator=(const DataSource&) = delete;

    virtual std::string_view Name() const = 0;  // venue name, e.g. "kraken"

    // Historical OHLCV bars with start <= open_time < end, oldest first. The
    // bar that is still forming (open_time + interval > now) is never returned.
    // Pages through the provider's API when the range exceeds one request.
    virtual types::Result<std::vector<types::Bar>> GetBars(
        const types::Symbol& symbol, types::Timeframe timeframe,
        types::Timestamp start, types::Timestamp end) = 0;

    // Streams quotes over a WebSocket. The implementation reconnects with
    // backoff and resubscribes after disconnects, and merges partial updates so
    // every delivered Quote carries the latest known value of each field.
    virtual types::Result<std::unique_ptr<Subscription>> StreamQuotes(
        const std::vector<std::string>& symbols, QuoteCallback callback) = 0;

    // Streams each bar of `timeframe` once, when it closes (never the bar that
    // is still forming). Reconnects like StreamQuotes; bars that closed while
    // disconnected are not replayed, so backfill the gap with GetBars (saving
    // is idempotent). Providers without a bar stream return kNotImplemented.
    virtual types::Result<std::unique_ptr<Subscription>> StreamBars(
        const std::vector<std::string>& symbols, types::Timeframe timeframe,
        BarCallback callback) {
        (void)symbols;
        (void)timeframe;
        (void)callback;
        return types::MakeError(types::ErrorCategory::kNotImplemented,
                                std::string(Name()) + " does not stream bars");
    }

    // Public trades with start <= time < end, oldest first. Pages through the
    // provider's API. Providers without a trade history return
    // kNotImplemented.
    virtual types::Result<std::vector<types::MarketTrade>> GetTrades(
        const types::Symbol& symbol, types::Timestamp start,
        types::Timestamp end) {
        (void)symbol;
        (void)start;
        (void)end;
        return types::MakeError(
            types::ErrorCategory::kNotImplemented,
            std::string(Name()) + " has no trade history");
    }

    // Tick size, lot size and minimum order size; fetched once, then cached.
    virtual types::Result<types::SymbolInfo> GetSymbolInfo(
        const types::Symbol& symbol) = 0;

    // When the provider's market can be traded: always, by default (crypto
    // exchanges never close). Orders are refused while it is closed, the
    // paper venue fills nothing, and the runner's gap backfill skips closed
    // time (see strategy::Runner).
    virtual std::shared_ptr<const types::MarketHours> Hours() const {
        return types::MarketHours::AlwaysOpen();
    }

    // For a futures root, the contract its data comes from now (IBKR:
    // "NQH7"), which changes at the roll; empty when the symbol is not
    // known yet, or is not a future (every other provider).
    virtual std::string Contract(const types::Symbol& symbol) const {
        (void)symbol;
        return {};
    }
};

}  // namespace kestrel::data
