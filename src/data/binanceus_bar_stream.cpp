#include "kestrel/data/binanceus_bar_stream.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>

#include "kestrel/data/guarded_callback.hpp"
#include "kestrel/data/symbols.hpp"
#include "kestrel/util/json.hpp"

namespace kestrel::data {

using nlohmann::json;

namespace {

std::optional<std::pair<types::Symbol, types::Bar>> ParseClosedKlineData(
    const json& data) {
    if (!data.is_object()) {
        return std::nullopt;
    }
    const auto k = data.find("k");
    const auto s = data.find("s");
    if (k == data.end() || !k->is_object() || s == data.end() ||
        !s->is_string()) {
        return std::nullopt;
    }
    const auto closed = k->find("x");
    if (closed == k->end() || !closed->is_boolean() || !closed->get<bool>()) {
        return std::nullopt;
    }
    const auto t = k->find("t");
    if (t == k->end() || !t->is_number_integer()) {
        return std::nullopt;
    }
    auto symbol = FromBinanceUSSymbol(s->get<std::string>());
    if (!symbol) {
        spdlog::warn("binanceus ws: {}", symbol.error().message);
        return std::nullopt;
    }

    types::Bar bar;
    bar.open_time = types::FromEpochMillis(t->get<std::int64_t>());
    const std::pair<const char*, types::Decimal*> fields[] = {
        {"o", &bar.open},
        {"h", &bar.high},
        {"l", &bar.low},
        {"c", &bar.close},
        {"v", &bar.volume}};
    for (const auto& [key, out] : fields) {
        const auto it = k->find(key);
        if (it == k->end()) {
            spdlog::warn("binanceus ws: kline missing '{}'", key);
            return std::nullopt;
        }
        auto d = util::JsonDecimal(*it);
        if (!d) {
            spdlog::warn("binanceus ws: bad kline '{}': {}", key,
                         d.error().message);
            return std::nullopt;
        }
        *out = *d;
    }
    return std::make_pair(std::move(*symbol), bar);
}

std::vector<std::string> StreamsFor(
    const std::vector<std::string>& native_symbols,
    const std::string& interval) {
    std::vector<std::string> out;
    out.reserve(native_symbols.size());
    for (auto symbol : native_symbols) {
        std::ranges::transform(symbol, symbol.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        symbol += "@kline_";
        symbol += interval;
        out.push_back(std::move(symbol));
    }
    return out;
}

BinanceUSWsHost::Callbacks MakeBarCallbacks(
    const std::vector<std::string>& stream_names, types::Timeframe timeframe,
    BarCallback callback) {
    auto shared_cb = std::make_shared<BarCallback>(std::move(callback));
    BinanceUSWsHost::Callbacks callbacks;
    const BinanceUSWsHost::StreamHandler route =
        [shared_cb, timeframe](std::string_view, const json& data,
                               types::Timestamp) {
            const auto bar = ParseClosedKlineData(data);
            if (!bar) {
                return;
            }
            CallGuarded("binanceus ws: bar callback", *shared_cb, bar->first,
                        timeframe, bar->second);
        };
    for (const auto& name : stream_names) {
        callbacks.streams.emplace(name, route);
    }
    return callbacks;
}

}  // namespace

std::optional<std::pair<types::Symbol, types::Bar>> ParseBinanceUSClosedKline(
    const json& message) {
    const auto unwrapped = UnwrapBinanceUSCombinedMessage(message);
    if (!unwrapped) {
        return std::nullopt;
    }
    return ParseClosedKlineData(*unwrapped->second);
}

std::string BinanceUSBarStream::BuildUrl(
    const std::string& ws_base_url,
    const std::vector<std::string>& native_symbols,
    const std::string& interval) {
    return BuildBinanceUSCombinedUrl(ws_base_url,
                                     StreamsFor(native_symbols, interval));
}

BinanceUSBarStream::BinanceUSBarStream(
    const std::string& ws_base_url,
    const std::vector<std::string>& native_symbols, types::Timeframe timeframe,
    const std::string& interval, BarCallback callback,
    std::chrono::milliseconds silence_timeout,
    std::unique_ptr<BinanceUSSocket> socket)
    : mHost(BuildUrl(ws_base_url, native_symbols, interval),
            MakeBarCallbacks(StreamsFor(native_symbols, interval), timeframe,
                             std::move(callback)),
            BinanceUSWsHost::Options{silence_timeout, types::Now},
            std::move(socket)) {}

BinanceUSBarStream::~BinanceUSBarStream() { Stop(); }

void BinanceUSBarStream::Start() { mHost.Start(); }

void BinanceUSBarStream::Stop() { mHost.Stop(); }

}  // namespace kestrel::data
