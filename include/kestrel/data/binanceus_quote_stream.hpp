#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "kestrel/data/binanceus_ws_host.hpp"
#include "kestrel/data/data_source.hpp"

namespace kestrel::data {

// Turns Binance.US combined-stream messages ({"stream":..., "data":...}) into
// Quotes, keeping the latest known value of every field per symbol. Handles
// the bookTicker (bid/ask) and trade (last price/size) streams.
class BinanceUSStreamMerger {
   public:
    // `message` must come from util::ParseJson. Unrecognised messages produce
    // no quotes.
    std::vector<types::Quote> Apply(const nlohmann::json& message,
                                    types::Timestamp received);
    // Applies an already-unwrapped combined-stream payload.
    std::optional<types::Quote> ApplyStream(std::string_view stream,
                                            const nlohmann::json& data,
                                            types::Timestamp received);
    // Forget accumulated state (called on reconnect).
    void Reset();

   private:
    std::mutex mMutex;
    std::unordered_map<types::Symbol, types::Quote> mState;
};

// WebSocket subscription to the combined bookTicker + trade streams for a set
// of symbols, backed by BinanceUSWsHost (separate socket per stream, 20 s ping,
// 500 ms..30 s reconnect backoff, silence watchdog and cross-thread Stop()
// drain).
class BinanceUSQuoteStream final : public Subscription {
   public:
    // `native_symbols` are upper-case Binance symbols such as "BTCUSD".
    BinanceUSQuoteStream(
        const std::string& ws_base_url,
        const std::vector<std::string>& native_symbols, QuoteCallback callback,
        std::chrono::milliseconds silence_timeout = std::chrono::seconds(60),
        std::unique_ptr<BinanceUSSocket> socket = nullptr,
        std::function<types::Timestamp()> clock = types::Now);
    ~BinanceUSQuoteStream() override;

    void Start();
    void Stop() override;

    std::uint64_t ReconnectCount() const noexcept override {
        return mHost.ReconnectCount();
    }

    // wss://host:port/stream?streams=btcusd@bookTicker/btcusd@trade/...
    static std::string BuildUrl(const std::string& ws_base_url,
                                const std::vector<std::string>& native_symbols);

   private:
    BinanceUSWsHost mHost;
};

}  // namespace kestrel::data
