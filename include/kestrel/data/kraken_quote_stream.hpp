#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "kestrel/data/data_source.hpp"

namespace kestrel::data {

// Turns Kraken v2 "ticker" messages into Quotes, keeping the latest known
// value of every field per symbol so partial updates yield complete quotes.
class KrakenTickerMerger {
   public:
    // `message` must come from util::ParseJson. Non-ticker messages (heartbeat,
    // status, subscribe acks) produce no quotes.
    std::vector<types::Quote> Apply(const nlohmann::json& message,
                                    types::Timestamp received);
    // Forget accumulated state (called on reconnect so stale fields can't leak
    // into the fresh snapshot).
    void Reset();

   private:
    std::mutex mMutex;
    std::unordered_map<types::Symbol, types::Quote> mState;
};

// WebSocket seam for KrakenQuoteStream so tests can drive open, message,
// close, and silence-induced reconnects without network I/O.
class KrakenQuoteSocket {
   public:
    enum class Event { kOpen, kMessage, kClose };
    using Handler = std::function<void(Event, const std::string& text)>;

    virtual ~KrakenQuoteSocket() = default;
    KrakenQuoteSocket() = default;
    KrakenQuoteSocket(const KrakenQuoteSocket&) = delete;
    KrakenQuoteSocket& operator=(const KrakenQuoteSocket&) = delete;

    virtual void Start(const std::string& url, Handler handler) = 0;
    virtual void Send(const std::string& text) = 0;
    // Closes the current connection so automatic reconnection reconnects.
    virtual void Close() = 0;
    // Closes for good and joins the socket thread.
    virtual void Stop() = 0;
};

std::unique_ptr<KrakenQuoteSocket> MakeKrakenQuoteSocket();

// WebSocket subscription to Kraken's v2 ticker channel. Reconnects with
// exponential backoff (IXWebSocket's built-in automatic reconnection) and
// resubscribes on every (re)connect. Kraken v2 sends a heartbeat roughly every
// second, so an open connection that hears nothing for `silence_timeout` (60 s)
// is closed by the watchdog and reconnected automatically.
class KrakenQuoteStream final : public Subscription {
   public:
    KrakenQuoteStream(
        std::string url, std::vector<std::string> ws_symbols,
        QuoteCallback callback,
        std::chrono::milliseconds silence_timeout = std::chrono::seconds(60),
        std::unique_ptr<KrakenQuoteSocket> socket = nullptr);
    ~KrakenQuoteStream() override;

    void Start();
    void Stop() override;
    std::uint64_t ReconnectCount() const noexcept override {
        return mReconnects.load(std::memory_order_relaxed);
    }

   private:
    void OnEvent(KrakenQuoteSocket::Event event, const std::string& text);
    void OnMessage(const std::string& text);
    void Subscribe();
    void WatchLoop();

    std::string mUrl;
    std::vector<std::string> mSymbols;
    QuoteCallback mCallback;
    std::chrono::milliseconds mSilenceTimeout;
    KrakenTickerMerger mMerger;
    std::unique_ptr<KrakenQuoteSocket> mSocket;

    std::mutex mWatchMutex;
    std::condition_variable mWatchWake;
    bool mStopping = false;
    bool mConnected = false;
    std::uint64_t mOpens = 0;
    std::atomic<std::uint64_t> mReconnects{0};
    std::atomic<std::chrono::steady_clock::rep> mLastActivity{0};
    std::thread mWatchdog;
};

}  // namespace kestrel::data
