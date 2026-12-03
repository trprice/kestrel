#include "kestrel/data/kraken_quote_stream.hpp"

#include <ixwebsocket/IXWebSocket.h>
#include <spdlog/spdlog.h>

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
        spdlog::warn("kraken ticker: bad '{}' value: {}", key,
                     d.error().message);
    }
}

std::string JsonString(const json& obj, const char* key,
                       std::string_view fallback = "") {
    const auto it = obj.find(key);
    return it != obj.end() && it->is_string() ? it->get<std::string>()
                                              : std::string(fallback);
}

bool JsonBool(const json& obj, const char* key, bool fallback = false) {
    const auto it = obj.find(key);
    return it != obj.end() && it->is_boolean() ? it->get<bool>() : fallback;
}

class IxKrakenQuoteSocket final : public KrakenQuoteSocket {
   public:
    ~IxKrakenQuoteSocket() override { Stop(); }

    void Start(const std::string& url, Handler handler) override {
        mSocket.setUrl(url);
        mSocket.setPingInterval(20);
        mSocket.enableAutomaticReconnection();
        mSocket.setMinWaitBetweenReconnectionRetries(500);
        mSocket.setMaxWaitBetweenReconnectionRetries(
            30'000);  // backoff doubles up to this
        mSocket.setOnMessageCallback([handler = std::move(handler)](
                                         const ix::WebSocketMessagePtr& msg) {
            switch (msg->type) {
                case ix::WebSocketMessageType::Open:
                    handler(Event::kOpen, "");
                    break;
                case ix::WebSocketMessageType::Message:
                    handler(Event::kMessage, msg->str);
                    break;
                case ix::WebSocketMessageType::Close:
                    handler(Event::kClose,
                            std::to_string(msg->closeInfo.code) + " " +
                                msg->closeInfo.reason);
                    break;
                case ix::WebSocketMessageType::Error:
                    spdlog::warn(
                        "kraken ws: error: {} (retries {}, wait {} ms)",
                        msg->errorInfo.reason, msg->errorInfo.retries,
                        msg->errorInfo.wait_time);
                    break;
                default:
                    break;
            }
        });
        mSocket.start();
    }

    void Send(const std::string& text) override { mSocket.send(text); }
    void Close() override { mSocket.close(); }
    void Stop() override { mSocket.stop(); }

   private:
    ix::WebSocket mSocket;
};

}  // namespace

std::unique_ptr<KrakenQuoteSocket> MakeKrakenQuoteSocket() {
    return std::make_unique<IxKrakenQuoteSocket>();
}

std::vector<types::Quote> KrakenTickerMerger::Apply(const json& message,
                                                    types::Timestamp received) {
    std::vector<types::Quote> out;
    if (!message.is_object() || JsonString(message, "channel") != "ticker") {
        return out;
    }
    const auto data = message.find("data");
    if (data == message.end() || !data->is_array()) {
        return out;
    }

    std::lock_guard lock(mMutex);
    for (const auto& item : *data) {
        if (!item.is_object() || !item.contains("symbol") ||
            !item["symbol"].is_string()) {
            continue;
        }
        auto symbol = FromKrakenSymbol(item["symbol"].get<std::string>());
        if (!symbol) {
            spdlog::warn("kraken ticker: {}", symbol.error().message);
            continue;
        }
        types::Quote update;
        update.symbol = *symbol;
        update.venue = "kraken";
        update.received_time = received;
        ReadDecimal(item, "bid", update.bid);
        ReadDecimal(item, "bid_qty", update.bid_size);
        ReadDecimal(item, "ask", update.ask);
        ReadDecimal(item, "ask_qty", update.ask_size);
        ReadDecimal(item, "last", update.last);
        // The v2 ticker carries no last-trade size, so last_size stays unset.
        if (item.contains("timestamp") && item["timestamp"].is_string()) {
            if (auto t =
                    types::ParseIso8601(item["timestamp"].get<std::string>())) {
                update.exchange_time = *t;
            }
        }
        auto& merged = mState[update.symbol];
        merged.MergeFrom(update);
        out.push_back(merged);
    }
    return out;
}

void KrakenTickerMerger::Reset() {
    std::lock_guard lock(mMutex);
    mState.clear();
}

KrakenQuoteStream::KrakenQuoteStream(
    std::string url, std::vector<std::string> ws_symbols,
    QuoteCallback callback, std::chrono::milliseconds silence_timeout,
    std::unique_ptr<KrakenQuoteSocket> socket)
    : mUrl(std::move(url)),
      mSymbols(std::move(ws_symbols)),
      mCallback(std::move(callback)),
      mSilenceTimeout(silence_timeout),
      mSocket(socket ? std::move(socket) : MakeKrakenQuoteSocket()) {}

KrakenQuoteStream::~KrakenQuoteStream() { Stop(); }

void KrakenQuoteStream::Start() {
    if (!mSocket) {
        return;
    }
    {
        std::lock_guard lock(mWatchMutex);
        mStopping = false;
    }
    mSocket->Start(mUrl, [this](KrakenQuoteSocket::Event event,
                                const std::string& text) {
        OnEvent(event, text);
    });
    if (mSilenceTimeout.count() > 0 && !mWatchdog.joinable()) {
        mWatchdog = std::thread([this] { WatchLoop(); });
    }
}

void KrakenQuoteStream::Stop() {
    {
        std::lock_guard lock(mWatchMutex);
        mStopping = true;
        mConnected = false;
    }
    mWatchWake.notify_all();
    if (mWatchdog.joinable()) {
        mWatchdog.join();
    }
    if (mSocket) {
        mSocket->Stop();
        mSocket.reset();
    }
}

void KrakenQuoteStream::OnEvent(KrakenQuoteSocket::Event event,
                                const std::string& text) {
    using SteadyClock = std::chrono::steady_clock;
    switch (event) {
        case KrakenQuoteSocket::Event::kOpen:
            spdlog::info("kraken ws: connected to {}", mUrl);
            mLastActivity.store(SteadyClock::now().time_since_epoch().count());
            {
                std::lock_guard lock(mWatchMutex);
                if (!mStopping) {
                    mConnected = true;
                    if (mOpens++ > 0) {
                        mReconnects.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            mWatchWake.notify_all();
            mMerger.Reset();
            Subscribe();  // subscriptions don't survive a reconnect
            break;
        case KrakenQuoteSocket::Event::kMessage:
            mLastActivity.store(SteadyClock::now().time_since_epoch().count());
            OnMessage(text);
            break;
        case KrakenQuoteSocket::Event::kClose:
            {
                std::lock_guard lock(mWatchMutex);
                mConnected = false;
            }
            spdlog::warn("kraken ws: closed ({})", text);
            break;
    }
}

void KrakenQuoteStream::WatchLoop() {
    using SteadyClock = std::chrono::steady_clock;
    std::unique_lock lock(mWatchMutex);
    while (!mStopping) {
        if (!mConnected) {
            mWatchWake.wait(lock, [this] { return mStopping || mConnected; });
            continue;
        }
        const SteadyClock::time_point last{
            SteadyClock::duration{mLastActivity.load()}};
        const auto deadline = last + mSilenceTimeout;
        const auto now = SteadyClock::now();
        if (now < deadline) {
            mWatchWake.wait_until(lock, deadline);
            continue;
        }
        spdlog::warn(
            "kraken ws: nothing from Kraken for {} s, not even a heartbeat; "
            "reconnecting",
            std::chrono::duration_cast<std::chrono::seconds>(mSilenceTimeout)
                .count());
        mConnected = false;
        mLastActivity.store(now.time_since_epoch().count());
        lock.unlock();
        mSocket->Close();
        lock.lock();
    }
}

void KrakenQuoteStream::Subscribe() {
    json request = {{"method", "subscribe"},
                    {"params", {{"channel", "ticker"}, {"symbol", mSymbols}}}};
    mSocket->Send(request.dump());
}

void KrakenQuoteStream::OnMessage(const std::string& text) {
    auto parsed = util::ParseJson(text);
    if (!parsed) {
        spdlog::warn("kraken ws: unparseable message: {}",
                     parsed.error().message);
        return;
    }
    const json& msg = *parsed;
    if (msg.is_object() && JsonString(msg, "method") == "subscribe") {
        if (!JsonBool(msg, "success", false)) {
            spdlog::error("kraken ws: subscription rejected: {}",
                          JsonString(msg, "error", "unknown error"));
        }
        return;
    }
    for (const auto& quote : mMerger.Apply(msg, types::Now())) {
        CallGuarded("kraken ws: quote callback", mCallback, quote);
    }
}

}  // namespace kestrel::data
