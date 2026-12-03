#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "kestrel/data/binanceus_ws_host.hpp"
#include "kestrel/data/data_source.hpp"

namespace kestrel::data {

// Extracts a completed bar from a combined-stream kline message
// ({"stream":"btcusd@kline_1m","data":{"e":"kline","k":{...,"x":true}}}).
// Returns nullopt for other messages and for klines that are still forming.
std::optional<std::pair<types::Symbol, types::Bar>> ParseBinanceUSClosedKline(
    const nlohmann::json& message);

// WebSocket subscription to the combined kline streams of one interval, backed
// by BinanceUSWsHost.
class BinanceUSBarStream final : public Subscription {
   public:
    // `native_symbols` are upper-case Binance symbols such as "BTCUSD";
    // `interval` is the Binance interval string for `timeframe`.
    BinanceUSBarStream(
        const std::string& ws_base_url,
        const std::vector<std::string>& native_symbols,
        types::Timeframe timeframe, const std::string& interval,
        BarCallback callback,
        std::chrono::milliseconds silence_timeout = std::chrono::seconds(60),
        std::unique_ptr<BinanceUSSocket> socket = nullptr);
    ~BinanceUSBarStream() override;

    void Start();
    void Stop() override;

    std::uint64_t ReconnectCount() const noexcept override {
        return mHost.ReconnectCount();
    }

    // wss://host:port/stream?streams=btcusd@kline_1m/ethusd@kline_1m/...
    static std::string BuildUrl(const std::string& ws_base_url,
                                const std::vector<std::string>& native_symbols,
                                const std::string& interval);

   private:
    BinanceUSWsHost mHost;
};

}  // namespace kestrel::data
