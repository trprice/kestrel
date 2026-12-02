#include "kestrel/data/binanceus_quote_stream.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>

#include "kestrel/data/guarded_callback.hpp"
#include "kestrel/data/symbols.hpp"
#include "kestrel/util/json.hpp"

namespace kestrel::data {

using nlohmann::json;

namespace {

void ReadDecimal(const json& item, const char* key,
                 std::optional<types::Decimal>& out) {
    const auto it = item.find(key);
    if (it == item.end() || it->is_null()) {
        return;
    }
    if (auto d = util::JsonDecimal(*it)) {
        out = *d;
    } else {
        spdlog::warn("binanceus ws: bad '{}' value: {}", key,
                     d.error().message);
    }
}

std::vector<std::string> StreamsFor(
    const std::vector<std::string>& native_symbols) {
    std::vector<std::string> out;
    out.reserve(native_symbols.size() * 2);
    for (auto symbol : native_symbols) {
        std::ranges::transform(symbol, symbol.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        out.push_back(symbol + "@bookTicker");
        out.push_back(symbol + "@trade");
    }
    return out;
}

}  // namespace

std::optional<types::Quote> BinanceUSStreamMerger::ApplyStream(
    std::string_view stream, const json& data, types::Timestamp received) {
    const bool is_trade = stream.ends_with("@trade");
    const bool is_book = stream.ends_with("@bookTicker");
    if ((!is_trade && !is_book) || !data.is_object()) {
        return std::nullopt;
    }
    const auto sym = data.find("s");
    if (sym == data.end() || !sym->is_string()) {
        return std::nullopt;
    }
    auto symbol = FromBinanceUSSymbol(sym->get<std::string>());
    if (!symbol) {
        spdlog::warn("binanceus ws: {}", symbol.error().message);
        return std::nullopt;
    }

    types::Quote update;
    update.symbol = *symbol;
    update.venue = "binanceus";
    update.received_time = received;
    if (is_book) {
        ReadDecimal(data, "b", update.bid);
        ReadDecimal(data, "B", update.bid_size);
        ReadDecimal(data, "a", update.ask);
        ReadDecimal(data, "A", update.ask_size);
    } else {
        ReadDecimal(data, "p", update.last);
        ReadDecimal(data, "q", update.last_size);
        // "m": the buyer was the maker, so the seller took liquidity.
        if (const auto m = data.find("m");
            m != data.end() && m->is_boolean()) {
            update.last_taker_side =
                m->get<bool>() ? types::Side::kSell : types::Side::kBuy;
        }
        if (const auto t = data.find("T");
            t != data.end() && t->is_number_integer()) {
            update.exchange_time =
                types::FromEpochMillis(t->get<std::int64_t>());
        }
    }

    std::lock_guard lock(mMutex);
    auto& merged = mState[update.symbol];
    merged.MergeFrom(update);
    return merged;
}

std::vector<types::Quote> BinanceUSStreamMerger::Apply(
    const json& message, types::Timestamp received) {
    std::vector<types::Quote> out;
    const auto unwrapped = UnwrapBinanceUSCombinedMessage(message);
    if (!unwrapped) {
        return out;
    }
    if (auto quote = ApplyStream(unwrapped->first, *unwrapped->second,
                                 received)) {
        out.push_back(std::move(*quote));
    }
    return out;
}

void BinanceUSStreamMerger::Reset() {
    std::lock_guard lock(mMutex);
    mState.clear();
}

std::string BinanceUSQuoteStream::BuildUrl(
    const std::string& ws_base_url,
    const std::vector<std::string>& native_symbols) {
    return BuildBinanceUSCombinedUrl(ws_base_url, StreamsFor(native_symbols));
}

namespace {

struct QuoteState {
    QuoteCallback callback;
    BinanceUSStreamMerger merger;
};

BinanceUSWsHost::Callbacks MakeQuoteCallbacks(
    const std::vector<std::string>& stream_names, QuoteCallback callback) {
    auto state = std::make_shared<QuoteState>();
    state->callback = std::move(callback);

    BinanceUSWsHost::Callbacks callbacks;
    callbacks.on_open = [state](bool) { state->merger.Reset(); };
    const BinanceUSWsHost::StreamHandler route =
        [state](std::string_view stream, const json& data,
                types::Timestamp received) {
            if (auto quote =
                    state->merger.ApplyStream(stream, data, received)) {
                CallGuarded("binanceus ws: quote callback", state->callback,
                            *quote);
            }
        };
    for (const auto& name : stream_names) {
        callbacks.streams.emplace(name, route);
    }
    return callbacks;
}

}  // namespace

BinanceUSQuoteStream::BinanceUSQuoteStream(
    const std::string& ws_base_url,
    const std::vector<std::string>& native_symbols, QuoteCallback callback,
    std::chrono::milliseconds silence_timeout,
    std::unique_ptr<BinanceUSSocket> socket,
    std::function<types::Timestamp()> clock)
    : mHost(BuildUrl(ws_base_url, native_symbols),
            MakeQuoteCallbacks(StreamsFor(native_symbols), std::move(callback)),
            BinanceUSWsHost::Options{silence_timeout, std::move(clock)},
            std::move(socket)) {}

BinanceUSQuoteStream::~BinanceUSQuoteStream() { Stop(); }

void BinanceUSQuoteStream::Start() { mHost.Start(); }

void BinanceUSQuoteStream::Stop() { mHost.Stop(); }

}  // namespace kestrel::data
