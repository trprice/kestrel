#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "kestrel/types/time.hpp"

namespace kestrel::data {

// WebSocket seam for Binance.US streams so tests can drive open, message,
// ping/pong heartbeat, close and silence-induced reconnects without TCP I/O.
class BinanceUSSocket {
   public:
    enum class Event { kOpen, kMessage, kHeartbeat, kClose };
    using Handler = std::function<void(Event, const std::string& text)>;

    virtual ~BinanceUSSocket() = default;
    BinanceUSSocket() = default;
    BinanceUSSocket(const BinanceUSSocket&) = delete;
    BinanceUSSocket& operator=(const BinanceUSSocket&) = delete;

    virtual void Start(const std::string& url, Handler handler) = 0;
    virtual void Send(const std::string& text) = 0;
    // Closes the current connection so automatic reconnection reconnects.
    virtual void Close() = 0;
    // Stops automatic reconnection once the current connection closes.
    virtual void StopReconnecting() {}
    // Closes for good and joins the socket thread.
    virtual void Stop() = 0;
    // True when called on the socket's own background thread, where Stop()
    // would otherwise join itself.
    virtual bool IsOnSocketThread() const { return false; }
};

// The real socket on IXWebSocket (20 s ping, 500 ms..30 s reconnect backoff).
std::unique_ptr<BinanceUSSocket> MakeBinanceUSSocket();

// Builds <ws_base_url>/stream?streams=<s1>/<s2>/... without double slashes.
std::string BuildBinanceUSCombinedUrl(
    std::string_view ws_base_url, const std::vector<std::string>& streams);

// Unwraps a Binance.US combined-stream envelope {"stream": name, "data": obj}.
std::optional<std::pair<std::string_view, const nlohmann::json*>>
UnwrapBinanceUSCombinedMessage(const nlohmann::json& message);

// Shared WebSocket host for Binance.US quote, bar and user-data streams. Each
// stream owns its own BinanceUSWsHost (and therefore its own socket) so a drop
// or endpoint rotation on one stream does not take down the others.
//
// Parses incoming JSON with ExactNumberSax (util::ParseJson), routes combined
// {"stream", "data"} messages by stream name, forwards raw JSON messages for
// the WebSocket API, wraps every callback in CallGuarded, counts reconnects,
// reconnects open connections silent past `silence_timeout` (no messages and
// no ping/pong frames), and drains in-flight callbacks on cross-thread Stop().
class BinanceUSWsHost {
   public:
    using StreamHandler = std::function<void(std::string_view stream,
                                             const nlohmann::json& data,
                                             types::Timestamp received)>;
    using MessageHandler = std::function<void(const nlohmann::json& message,
                                              types::Timestamp received)>;

    struct StringHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const noexcept {
            return std::hash<std::string_view>{}(s);
        }
    };

    using StreamMap =
        std::unordered_map<std::string, StreamHandler, StringHash,
                           std::equal_to<>>;

    struct Callbacks {
        // `reconnected` is false on the first kOpen and true on subsequent
        // ones.
        std::function<void(bool reconnected)> on_open;
        std::function<void(std::string_view reason)> on_close;
        // Exact stream-name routes for combined {"stream", "data"} frames.
        StreamMap streams;
        // Fallback for combined {"stream", "data"} frames not in `streams`.
        StreamHandler on_stream;
        // Raw JSON handler (used by the WebSocket API user-data stream).
        MessageHandler on_message;
        // Called when an incoming kMessage frame is not valid JSON.
        std::function<void(std::string_view reason)> on_parse_error;
        // Optional best-effort farewell message sent if connected when Stop()
        // begins (before closing and draining).
        std::function<std::string()> on_stop;
    };

    struct Options {
        std::chrono::milliseconds silence_timeout{60'000};
        std::function<types::Timestamp()> clock = types::Now;
    };

    BinanceUSWsHost(std::string url, Callbacks callbacks)
        : BinanceUSWsHost(std::move(url), std::move(callbacks), Options{},
                          nullptr) {}
    BinanceUSWsHost(std::string url, Callbacks callbacks, Options options,
                    std::unique_ptr<BinanceUSSocket> socket = nullptr);
    ~BinanceUSWsHost();

    BinanceUSWsHost(const BinanceUSWsHost&) = delete;
    BinanceUSWsHost& operator=(const BinanceUSWsHost&) = delete;

    void Start();
    // Stops reconnecting, joins the watchdog, and blocks until any in-flight
    // callback on another thread finishes (safe to call re-entrantly from a
    // callback thread as well).
    void Stop();

    // Sends `text` if currently connected and not stopping.
    bool Send(const std::string& text);
    // Closes the current connection so automatic reconnection reconnects.
    void Reconnect();
    // Schedules Reconnect() after `delay` on the watchdog thread without
    // blocking the caller (cancelled if the connection closes or Stop() runs).
    void ReconnectAfter(std::chrono::milliseconds delay);

    // Number of reconnects after the initial connection (0 before the 2nd
    // kOpen).
    std::uint64_t ReconnectCount() const noexcept;

   private:
    struct State;
    static void OnEvent(const std::shared_ptr<State>& state,
                        BinanceUSSocket::Event event, const std::string& text);
    static void WatchLoop(const std::shared_ptr<State>& state,
                          std::chrono::milliseconds timeout);
    void StopImpl(bool from_destructor);

    std::shared_ptr<State> mState;
    std::chrono::milliseconds mSilenceTimeout;
};

}  // namespace kestrel::data
