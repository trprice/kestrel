#include "kestrel/data/binanceus_ws_host.hpp"

#include <ixwebsocket/IXWebSocket.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "kestrel/data/guarded_callback.hpp"
#include "kestrel/util/json.hpp"

namespace kestrel::data {

namespace {

class IxBinanceUSSocket final : public BinanceUSSocket {
   public:
    IxBinanceUSSocket()
        : mIxState(std::make_shared<IxState>()),
          mSocket(std::make_unique<ix::WebSocket>()) {}

    ~IxBinanceUSSocket() override {
        mIxState->stopped.store(true, std::memory_order_release);
        std::unique_ptr<ix::WebSocket> ws;
        {
            std::lock_guard lock(mMutex);
            ws = std::move(mSocket);
        }
        if (!ws) {
            return;
        }
        if (IsOnSocketThread()) {
            ws->disableAutomaticReconnection();
            ws->close();
            std::thread([owned = std::move(ws)] { owned->stop(); }).detach();
            return;
        }
        ws->stop();
    }

    void Start(const std::string& url, Handler handler) override {
        std::lock_guard lock(mMutex);
        if (!mSocket) {
            return;
        }
        mSocket->setUrl(url);
        mSocket->setPingInterval(20);
        mSocket->enableAutomaticReconnection();
        mSocket->setMinWaitBetweenReconnectionRetries(500);
        mSocket->setMaxWaitBetweenReconnectionRetries(30'000);
        mSocket->setOnMessageCallback(
            [ix_state = mIxState, handler = std::move(handler)](
                const ix::WebSocketMessagePtr& msg) {
                if (ix_state->stopped.load(std::memory_order_acquire)) {
                    return;
                }
                struct ScopedSocketThread {
                    std::atomic<std::thread::id>& slot;
                    explicit ScopedSocketThread(
                        std::atomic<std::thread::id>& s)
                        : slot(s) {
                        slot.store(std::this_thread::get_id(),
                                   std::memory_order_relaxed);
                    }
                    ~ScopedSocketThread() {
                        slot.store(std::thread::id{},
                                   std::memory_order_relaxed);
                    }
                } guard(ix_state->callback_thread);

                switch (msg->type) {
                    case ix::WebSocketMessageType::Open:
                        handler(Event::kOpen, "");
                        break;
                    case ix::WebSocketMessageType::Message:
                        handler(Event::kMessage, msg->str);
                        break;
                    case ix::WebSocketMessageType::Ping:
                    case ix::WebSocketMessageType::Pong:
                        handler(Event::kHeartbeat, "");
                        break;
                    case ix::WebSocketMessageType::Close:
                        handler(Event::kClose,
                                std::to_string(msg->closeInfo.code) + " " +
                                    msg->closeInfo.reason);
                        break;
                    case ix::WebSocketMessageType::Error:
                        spdlog::warn(
                            "binanceus ws: error: {} (retries {}, wait {} ms)",
                            msg->errorInfo.reason, msg->errorInfo.retries,
                            msg->errorInfo.wait_time);
                        break;
                    default:
                        break;
                }
            });
        mSocket->start();
    }

    void Send(const std::string& text) override {
        std::lock_guard lock(mMutex);
        if (mSocket) {
            mSocket->send(text);
        }
    }

    void Close() override {
        std::lock_guard lock(mMutex);
        if (mSocket) {
            mSocket->close();
        }
    }

    void StopReconnecting() override {
        std::lock_guard lock(mMutex);
        if (mSocket) {
            mSocket->disableAutomaticReconnection();
        }
    }

    void Stop() override {
        mIxState->stopped.store(true, std::memory_order_release);
        if (IsOnSocketThread()) {
            std::lock_guard lock(mMutex);
            if (mSocket) {
                mSocket->disableAutomaticReconnection();
                mSocket->close();
            }
            return;
        }
        std::unique_ptr<ix::WebSocket> ws;
        {
            std::lock_guard lock(mMutex);
            ws = std::move(mSocket);
        }
        if (ws) {
            ws->stop();
        }
    }

    bool IsOnSocketThread() const override {
        return std::this_thread::get_id() ==
               mIxState->callback_thread.load(std::memory_order_relaxed);
    }

   private:
    struct IxState {
        std::atomic<std::thread::id> callback_thread{};
        std::atomic<bool> stopped{false};
    };

    std::shared_ptr<IxState> mIxState;
    std::mutex mMutex;
    std::unique_ptr<ix::WebSocket> mSocket;
};

}  // namespace

std::unique_ptr<BinanceUSSocket> MakeBinanceUSSocket() {
    return std::make_unique<IxBinanceUSSocket>();
}

std::string BuildBinanceUSCombinedUrl(
    std::string_view ws_base_url, const std::vector<std::string>& streams) {
    while (ws_base_url.ends_with('/')) {
        ws_base_url.remove_suffix(1);
    }
    std::string url(ws_base_url);
    url += "/stream?streams=";
    for (std::size_t i = 0; i < streams.size(); ++i) {
        if (i > 0) {
            url += '/';
        }
        url += streams[i];
    }
    return url;
}

std::optional<std::pair<std::string_view, const nlohmann::json*>>
UnwrapBinanceUSCombinedMessage(const nlohmann::json& message) {
    if (!message.is_object()) {
        return std::nullopt;
    }
    const auto stream = message.find("stream");
    const auto data = message.find("data");
    if (stream == message.end() || !stream->is_string() ||
        data == message.end() || !data->is_object()) {
        return std::nullopt;
    }
    return std::make_pair(
        std::string_view(stream->get_ref<const std::string&>()), &*data);
}

struct BinanceUSWsHost::State {
    std::string url;
    std::function<types::Timestamp()> clock;

    std::mutex mutex;
    std::condition_variable watch_cv;
    std::condition_variable done_cv;

    Callbacks callbacks;
    std::shared_ptr<BinanceUSSocket> socket;
    std::thread watchdog;

    bool started = false;
    bool stopping = false;
    bool connected = false;
    bool host_destroyed = false;
    bool stopping_socket = false;

    std::size_t active_callbacks = 0;
    std::size_t stop_waiters = 0;
    std::size_t teardown_steps = 0;
    std::vector<std::thread::id> callback_threads;

    std::uint64_t opens = 0;
    std::atomic<std::uint64_t> reconnects{0};
    std::atomic<std::chrono::steady_clock::rep> last_activity{0};
    std::optional<std::chrono::steady_clock::time_point> reconnect_at;
};

BinanceUSWsHost::BinanceUSWsHost(std::string url, Callbacks callbacks,
                                 Options options,
                                 std::unique_ptr<BinanceUSSocket> socket)
    : mState(std::make_shared<State>()),
      mSilenceTimeout(options.silence_timeout) {
    mState->url = std::move(url);
    mState->clock = options.clock ? std::move(options.clock) : types::Now;
    mState->callbacks = std::move(callbacks);
    mState->socket =
        std::shared_ptr<BinanceUSSocket>(socket ? std::move(socket)
                                                : MakeBinanceUSSocket());
}

BinanceUSWsHost::~BinanceUSWsHost() { StopImpl(true); }

void BinanceUSWsHost::Start() {
    std::shared_ptr<BinanceUSSocket> sock;
    std::string url;
    {
        std::lock_guard lock(mState->mutex);
        if (mState->started || mState->stopping || !mState->socket) {
            return;
        }
        mState->started = true;
        sock = mState->socket;
        url = mState->url;
    }

    auto state = mState;
    sock->Start(url,
                [state](BinanceUSSocket::Event event, const std::string& text) {
                    OnEvent(state, event, text);
                });

    if (mSilenceTimeout.count() > 0) {
        std::lock_guard lock(mState->mutex);
        if (!mState->stopping && !mState->watchdog.joinable()) {
            const auto timeout = mSilenceTimeout;
            mState->watchdog =
                std::thread([state, timeout] { WatchLoop(state, timeout); });
        }
    }
}

void BinanceUSWsHost::Stop() { StopImpl(false); }

void BinanceUSWsHost::StopImpl(bool from_destructor) {
    std::thread watchdog_to_join;
    std::function<std::string()> on_stop;
    std::shared_ptr<BinanceUSSocket> farewell_sock;
    std::shared_ptr<BinanceUSSocket> reentrant_sock;
    bool was_started = false;
    bool in_callback = false;
    bool has_teardown_work = false;
    {
        std::lock_guard lock(mState->mutex);
        if (from_destructor) {
            mState->host_destroyed = true;
        }
        was_started = mState->started;
        const auto self = std::this_thread::get_id();
        in_callback =
            std::find(mState->callback_threads.begin(),
                      mState->callback_threads.end(),
                      self) != mState->callback_threads.end();
        const bool was_stopping = mState->stopping;
        const bool was_connected = mState->connected;
        mState->stopping = true;
        mState->connected = false;
        mState->reconnect_at.reset();
        if (!was_stopping && was_connected && mState->callbacks.on_stop) {
            on_stop = std::move(mState->callbacks.on_stop);
            farewell_sock = mState->socket;
        }
        if (mState->watchdog.joinable() && mState->watchdog.get_id() != self) {
            watchdog_to_join = std::move(mState->watchdog);
        }
        if ((on_stop && farewell_sock) || watchdog_to_join.joinable()) {
            ++mState->teardown_steps;
            has_teardown_work = true;
        }
        if (in_callback && mState->socket) {
            reentrant_sock = mState->socket;
        }
    }

    mState->watch_cv.notify_all();
    if (on_stop && farewell_sock) {
        std::string farewell;
        CallGuarded("binanceus ws: stop callback",
                    [&] { farewell = on_stop(); });
        if (!farewell.empty()) {
            farewell_sock->Send(farewell);
        }
    }
    if (watchdog_to_join.joinable()) {
        watchdog_to_join.join();
    }
    if (has_teardown_work) {
        std::lock_guard lock(mState->mutex);
        --mState->teardown_steps;
        mState->done_cv.notify_all();
    }
    if (in_callback) {
        if (reentrant_sock) {
            reentrant_sock->StopReconnecting();
            reentrant_sock->Close();
        }
        return;
    }

    std::shared_ptr<BinanceUSSocket> sock_to_stop;
    Callbacks dropped_callbacks;
    {
        std::unique_lock lock(mState->mutex);
        ++mState->stop_waiters;
        mState->done_cv.wait(lock, [&] {
            return mState->active_callbacks == 0 && !mState->stopping_socket &&
                   mState->teardown_steps == 0;
        });
        --mState->stop_waiters;
        dropped_callbacks = std::move(mState->callbacks);
        if (mState->socket) {
            sock_to_stop = std::move(mState->socket);
            if (was_started) {
                mState->stopping_socket = true;
            }
        }
    }
    if (sock_to_stop && was_started) {
        sock_to_stop->Stop();
        std::lock_guard lock(mState->mutex);
        mState->stopping_socket = false;
        mState->done_cv.notify_all();
    }
}

bool BinanceUSWsHost::Send(const std::string& text) {
    std::shared_ptr<BinanceUSSocket> sock;
    {
        std::lock_guard lock(mState->mutex);
        if (!mState->stopping && mState->connected) {
            sock = mState->socket;
        }
    }
    if (!sock) {
        return false;
    }
    sock->Send(text);
    return true;
}

void BinanceUSWsHost::Reconnect() {
    std::shared_ptr<BinanceUSSocket> sock;
    {
        std::lock_guard lock(mState->mutex);
        if (mState->stopping || !mState->connected) {
            return;
        }
        mState->connected = false;
        mState->reconnect_at.reset();
        mState->last_activity.store(
            std::chrono::steady_clock::now().time_since_epoch().count(),
            std::memory_order_relaxed);
        sock = mState->socket;
    }
    mState->watch_cv.notify_all();
    if (sock) {
        sock->Close();
    }
}

void BinanceUSWsHost::ReconnectAfter(std::chrono::milliseconds delay) {
    if (delay <= std::chrono::milliseconds::zero()) {
        Reconnect();
        return;
    }
    using SteadyClock = std::chrono::steady_clock;
    {
        std::lock_guard lock(mState->mutex);
        if (!mState->started || mState->stopping || !mState->connected) {
            return;
        }
        const auto due = SteadyClock::now() + delay;
        if (!mState->reconnect_at || due < *mState->reconnect_at) {
            mState->reconnect_at = due;
        }
        if (!mState->watchdog.joinable()) {
            auto state = mState;
            const auto timeout = mSilenceTimeout;
            mState->watchdog =
                std::thread([state, timeout] { WatchLoop(state, timeout); });
        }
    }
    mState->watch_cv.notify_all();
}

std::uint64_t BinanceUSWsHost::ReconnectCount() const noexcept {
    return mState->reconnects.load(std::memory_order_relaxed);
}

void BinanceUSWsHost::OnEvent(const std::shared_ptr<State>& state,
                              BinanceUSSocket::Event event,
                              const std::string& text) {
    using SteadyClock = std::chrono::steady_clock;

    struct ScopedDispatch {
        std::shared_ptr<State> st;
        bool active = false;

        explicit ScopedDispatch(std::shared_ptr<State> s) : st(std::move(s)) {
            std::lock_guard lock(st->mutex);
            if (st->stopping) {
                return;
            }
            ++st->active_callbacks;
            st->callback_threads.push_back(std::this_thread::get_id());
            active = true;
        }

        ~ScopedDispatch() {
            if (!active) {
                return;
            }
            Callbacks dropped_callbacks;
            std::shared_ptr<BinanceUSSocket> sock_to_stop;
            bool detach_stop = false;
            {
                std::lock_guard lock(st->mutex);
                const auto self = std::this_thread::get_id();
                if (auto it = std::find(st->callback_threads.begin(),
                                        st->callback_threads.end(), self);
                    it != st->callback_threads.end()) {
                    st->callback_threads.erase(it);
                }
                --st->active_callbacks;
                if (st->stopping && st->active_callbacks == 0) {
                    dropped_callbacks = std::move(st->callbacks);
                    if (st->stop_waiters == 0 && st->teardown_steps == 0 &&
                        st->socket && !st->stopping_socket && st->started) {
                        if (!st->socket->IsOnSocketThread()) {
                            sock_to_stop = std::move(st->socket);
                            st->stopping_socket = true;
                        } else if (st->host_destroyed) {
                            sock_to_stop = std::move(st->socket);
                            detach_stop = true;
                        }
                    }
                }
                st->done_cv.notify_all();
            }
            if (sock_to_stop) {
                if (detach_stop) {
                    std::thread([s = std::move(sock_to_stop)] {
                        s->Stop();
                    }).detach();
                } else {
                    sock_to_stop->Stop();
                    std::lock_guard lock(st->mutex);
                    st->stopping_socket = false;
                    st->done_cv.notify_all();
                }
            }
        }
    } guard(state);

    if (!guard.active) {
        return;
    }

    switch (event) {
        case BinanceUSSocket::Event::kOpen: {
            spdlog::info("binanceus ws: connected to {}", state->url);
            state->last_activity.store(
                SteadyClock::now().time_since_epoch().count(),
                std::memory_order_relaxed);
            bool reconnected = false;
            std::function<void(bool)> on_open;
            {
                std::lock_guard lock(state->mutex);
                if (state->stopping) {
                    return;
                }
                state->connected = true;
                state->reconnect_at.reset();
                reconnected = state->opens++ > 0;
                if (reconnected) {
                    state->reconnects.fetch_add(1, std::memory_order_relaxed);
                }
                on_open = state->callbacks.on_open;
            }
            state->watch_cv.notify_all();
            if (on_open) {
                CallGuarded("binanceus ws: open callback", on_open,
                            reconnected);
            }
            return;
        }
        case BinanceUSSocket::Event::kHeartbeat:
            state->last_activity.store(
                SteadyClock::now().time_since_epoch().count(),
                std::memory_order_relaxed);
            return;
        case BinanceUSSocket::Event::kClose: {
            std::function<void(std::string_view)> on_close;
            {
                std::lock_guard lock(state->mutex);
                state->connected = false;
                state->reconnect_at.reset();
                if (!state->stopping) {
                    on_close = state->callbacks.on_close;
                }
            }
            state->watch_cv.notify_all();
            spdlog::warn("binanceus ws: closed ({})", text);
            if (on_close) {
                CallGuarded("binanceus ws: close callback", on_close,
                            std::string_view(text));
            }
            return;
        }
        case BinanceUSSocket::Event::kMessage:
            break;
    }

    state->last_activity.store(SteadyClock::now().time_since_epoch().count(),
                               std::memory_order_relaxed);
    const types::Timestamp received = state->clock();
    auto parsed = util::ParseJson(text);
    if (!parsed) {
        spdlog::warn("binanceus ws: unparseable message: {}",
                     parsed.error().message);
        std::function<void(std::string_view)> on_parse_error;
        {
            std::lock_guard lock(state->mutex);
            if (!state->stopping) {
                on_parse_error = state->callbacks.on_parse_error;
            }
        }
        if (on_parse_error) {
            CallGuarded("binanceus ws: parse error callback", on_parse_error,
                        std::string_view(parsed.error().message));
        }
        return;
    }

    StreamHandler stream_handler;
    MessageHandler message_handler;
    std::optional<std::pair<std::string_view, const nlohmann::json*>> unwrapped;
    {
        std::lock_guard lock(state->mutex);
        if (state->stopping) {
            return;
        }
        if (!state->callbacks.streams.empty() || state->callbacks.on_stream) {
            unwrapped = UnwrapBinanceUSCombinedMessage(*parsed);
            if (unwrapped) {
                const auto it =
                    state->callbacks.streams.find(unwrapped->first);
                if (it != state->callbacks.streams.end()) {
                    stream_handler = it->second;
                } else {
                    stream_handler = state->callbacks.on_stream;
                }
            }
        }
        message_handler = state->callbacks.on_message;
    }

    if (stream_handler && unwrapped) {
        CallGuarded("binanceus ws: stream callback", stream_handler,
                    unwrapped->first, *unwrapped->second, received);
    }
    if (message_handler) {
        CallGuarded("binanceus ws: message callback", message_handler, *parsed,
                    received);
    }
}

void BinanceUSWsHost::WatchLoop(const std::shared_ptr<State>& state,
                                std::chrono::milliseconds timeout) {
    using SteadyClock = std::chrono::steady_clock;
    std::unique_lock lock(state->mutex);
    while (!state->stopping) {
        if (!state->connected) {
            state->watch_cv.wait(
                lock, [&] { return state->stopping || state->connected; });
            continue;
        }
        std::optional<SteadyClock::time_point> deadline;
        bool for_silence = false;
        if (timeout.count() > 0) {
            const SteadyClock::time_point last{SteadyClock::duration{
                state->last_activity.load(std::memory_order_relaxed)}};
            deadline = last + timeout;
            for_silence = true;
        }
        if (state->reconnect_at &&
            (!deadline || *state->reconnect_at < *deadline)) {
            deadline = state->reconnect_at;
            for_silence = false;
        }
        if (!deadline) {
            state->watch_cv.wait(lock, [&] {
                return state->stopping || !state->connected ||
                       state->reconnect_at.has_value();
            });
            continue;
        }
        const auto now = SteadyClock::now();
        if (now < *deadline) {
            state->watch_cv.wait_until(lock, *deadline);
            continue;
        }
        if (for_silence) {
            spdlog::warn(
                "binanceus ws: nothing from Binance.US for {} s, not even a "
                "ping/pong; reconnecting",
                std::chrono::duration_cast<std::chrono::seconds>(timeout)
                    .count());
        }
        state->connected = false;
        state->reconnect_at.reset();
        state->last_activity.store(now.time_since_epoch().count(),
                                   std::memory_order_relaxed);
        auto sock = state->socket;
        lock.unlock();
        if (sock) {
            sock->Close();
        }
        lock.lock();
    }
}

}  // namespace kestrel::data
