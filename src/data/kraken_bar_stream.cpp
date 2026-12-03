#include "kestrel/data/kraken_bar_stream.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "kestrel/data/guarded_callback.hpp"
#include "kestrel/data/symbols.hpp"
#include "kestrel/util/json.hpp"

namespace kestrel::data {

using nlohmann::json;

namespace {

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

std::chrono::milliseconds ResolveBarLength(types::Timeframe timeframe,
                                           int interval_minutes) {
    if (const auto fixed = types::FixedDuration(timeframe)) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(*fixed);
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::minutes(interval_minutes));
}

}  // namespace

KrakenOhlcTracker::KrakenOhlcTracker(std::vector<types::Symbol> symbols,
                                     types::Timeframe timeframe,
                                     int interval_minutes,
                                     types::Timestamp started_at,
                                     std::chrono::milliseconds flush_grace)
    : mIntervalMinutes(interval_minutes),
      mBarLength(ResolveBarLength(timeframe, interval_minutes)),
      mStartedAt(started_at),
      mFlushGrace(std::max(std::chrono::milliseconds::zero(), flush_grace)) {
    for (auto& sym : symbols) {
        if (auto norm = FromKrakenSymbol(sym)) {
            mSubscribed.insert(std::move(*norm));
        } else {
            mSubscribed.insert(std::move(sym));
        }
    }
}

std::vector<std::pair<types::Symbol, types::Bar>> KrakenOhlcTracker::Apply(
    const json& message) {
    if (!message.is_object()) {
        return {};
    }
    if (JsonString(message, "channel") != "ohlc") {
        return {};
    }
    const std::string type = JsonString(message, "type");
    if (type != "snapshot" && type != "update") {
        spdlog::warn("kraken ohlc: unexpected message type '{}'", type);
        return {};
    }
    const auto data = message.find("data");
    if (data == message.end() || !data->is_array()) {
        spdlog::warn("kraken ohlc: 'data' is not an array");
        return {};
    }

    struct ParsedCandle {
        types::Symbol symbol;
        types::Bar bar;
    };
    std::vector<ParsedCandle> candles;
    candles.reserve(data->size());

    for (const auto& item : *data) {
        if (!item.is_object()) {
            spdlog::warn("kraken ohlc: candle entry is not an object");
            continue;
        }
        const auto sym_it = item.find("symbol");
        if (sym_it == item.end() || !sym_it->is_string()) {
            spdlog::warn("kraken ohlc: candle missing 'symbol'");
            continue;
        }
        auto symbol =
            FromKrakenSymbol(sym_it->get_ref<const std::string&>());
        if (!symbol) {
            spdlog::warn("kraken ohlc: {}", symbol.error().message);
            continue;
        }
        if (!mSubscribed.contains(*symbol)) {
            spdlog::warn("kraken ohlc: unexpected symbol '{}'", *symbol);
            continue;
        }
        if (const auto iv = item.find("interval");
            iv != item.end() && !iv->is_null()) {
            if (!iv->is_number_integer()) {
                spdlog::warn("kraken ohlc: bad 'interval' on {}", *symbol);
                continue;
            }
            const bool matches =
                iv->is_number_unsigned()
                    ? (mIntervalMinutes >= 0 &&
                       iv->get<std::uint64_t>() ==
                           static_cast<std::uint64_t>(mIntervalMinutes))
                    : (iv->get<std::int64_t>() ==
                       static_cast<std::int64_t>(mIntervalMinutes));
            if (!matches) {
                spdlog::warn(
                    "kraken ohlc: unexpected interval {} (expected {}) on {}",
                    iv->dump(), mIntervalMinutes, *symbol);
                continue;
            }
        }
        const auto ib = item.find("interval_begin");
        if (ib == item.end() || !ib->is_string()) {
            spdlog::warn("kraken ohlc: candle on {} missing 'interval_begin'",
                         *symbol);
            continue;
        }
        auto open_time =
            types::ParseIso8601(ib->get_ref<const std::string&>());
        if (!open_time) {
            spdlog::warn("kraken ohlc: bad 'interval_begin' on {}: {}",
                         *symbol, open_time.error().message);
            continue;
        }

        types::Bar bar;
        bar.open_time = *open_time;
        const std::pair<const char*, types::Decimal*> fields[] = {
            {"open", &bar.open},
            {"high", &bar.high},
            {"low", &bar.low},
            {"close", &bar.close},
            {"volume", &bar.volume}};
        bool ok = true;
        for (const auto& [key, dst] : fields) {
            const auto it = item.find(key);
            if (it == item.end() || it->is_null()) {
                spdlog::warn("kraken ohlc: candle on {} missing '{}'",
                             *symbol, key);
                ok = false;
                break;
            }
            auto d = util::JsonDecimal(*it);
            if (!d) {
                spdlog::warn("kraken ohlc: bad '{}' on {}: {}", key, *symbol,
                             d.error().message);
                ok = false;
                break;
            }
            *dst = *d;
        }
        if (!ok) {
            continue;
        }
        if (bar.open.Sign() <= 0 || bar.high.Sign() <= 0 ||
            bar.low.Sign() <= 0 || bar.close.Sign() <= 0 ||
            bar.volume.Sign() < 0 ||
            bar.high < std::max({bar.open, bar.low, bar.close}) ||
            bar.low > std::min({bar.open, bar.high, bar.close})) {
            spdlog::warn("kraken ohlc: invalid OHLCV values on {}", *symbol);
            continue;
        }
        candles.push_back(ParsedCandle{std::move(*symbol), bar});
    }

    std::ranges::stable_sort(
        candles, [](const ParsedCandle& a, const ParsedCandle& b) {
            return a.bar.open_time < b.bar.open_time;
        });

    // Only an update fills the intervals it skipped: a snapshot's gaps may be
    // history it left out, which the runner backfills from REST instead.
    const bool live = type == "update";
    std::vector<std::pair<types::Symbol, types::Bar>> out;
    for (auto& entry : candles) {
        const types::Symbol& symbol = entry.symbol;
        if (auto pend = mPending.find(symbol); pend != mPending.end()) {
            if (entry.bar.open_time == pend->second.open_time) {
                pend->second = entry.bar;
                continue;
            }
            if (entry.bar.open_time < pend->second.open_time) {
                continue;
            }
            // A newer interval has begun, so the pending candle is complete.
            Finish(symbol, pend->second, out);
            mPending.erase(pend);
        }
        const auto ref = mRef.find(symbol);
        if (ref != mRef.end() && entry.bar.open_time <= ref->second.open_time) {
            continue;
        }
        if (live && ref != mRef.end()) {
            FillQuietIntervals(symbol, entry.bar.open_time, std::nullopt, out);
        }
        const auto emitted = mLastEmitted.find(symbol);
        const bool already_out = emitted != mLastEmitted.end() &&
                                 entry.bar.open_time <= emitted->second;
        if (entry.bar.open_time + mBarLength <= mStartedAt || already_out) {
            // Complete before the run, or already delivered: a reference for
            // the next interval's open, not a bar to deliver.
            mRef[symbol] = entry.bar;
        } else {
            mPending[symbol] = entry.bar;
        }
    }
    return out;
}

void KrakenOhlcTracker::Finish(
    const types::Symbol& symbol, const types::Bar& bar,
    std::vector<std::pair<types::Symbol, types::Bar>>& out) {
    mRef[symbol] = bar;
    if (bar.open_time + mBarLength <= mStartedAt) {
        return;
    }
    if (const auto emitted = mLastEmitted.find(symbol);
        emitted != mLastEmitted.end() && bar.open_time <= emitted->second) {
        return;
    }
    mLastEmitted[symbol] = bar.open_time;
    out.emplace_back(symbol, bar);
}

void KrakenOhlcTracker::FillQuietIntervals(
    const types::Symbol& symbol, types::Timestamp before,
    std::optional<types::Timestamp> now,
    std::vector<std::pair<types::Symbol, types::Bar>>& out) {
    for (;;) {
        const auto ref = mRef.find(symbol);
        if (ref == mRef.end()) {
            return;
        }
        const types::Timestamp next = ref->second.open_time + mBarLength;
        if (next >= before ||
            (now && *now < next + mBarLength + mFlushGrace)) {
            return;
        }
        // No trade in the interval: Kraken's REST OHLC has a zero-volume bar
        // at the previous close there, and so does the stream.
        types::Bar quiet;
        quiet.open_time = next;
        quiet.open = ref->second.close;
        quiet.high = ref->second.close;
        quiet.low = ref->second.close;
        quiet.close = ref->second.close;
        quiet.volume = types::Decimal();
        Finish(symbol, quiet, out);
    }
}

std::vector<std::pair<types::Symbol, types::Bar>> KrakenOhlcTracker::FlushDue(
    types::Timestamp now) {
    std::vector<std::pair<types::Symbol, types::Bar>> due;
    for (const auto& symbol : mSubscribed) {
        if (const auto pend = mPending.find(symbol);
            pend != mPending.end() &&
            now >= pend->second.open_time + mBarLength + mFlushGrace) {
            Finish(symbol, pend->second, due);
            mPending.erase(pend);
        }
        const auto pend = mPending.find(symbol);
        FillQuietIntervals(symbol,
                           pend != mPending.end()
                               ? pend->second.open_time
                               : types::Timestamp::max(),
                           now, due);
    }
    std::ranges::sort(due, [](const auto& a, const auto& b) {
        if (a.second.open_time != b.second.open_time) {
            return a.second.open_time < b.second.open_time;
        }
        return a.first < b.first;
    });
    return due;
}

std::optional<types::Timestamp> KrakenOhlcTracker::EarliestFlushDeadline()
    const {
    std::optional<types::Timestamp> earliest;
    for (const auto& symbol : mSubscribed) {
        // The next interval to finish: after the last finished bar, or else
        // the pending one.
        std::optional<types::Timestamp> next;
        if (const auto ref = mRef.find(symbol); ref != mRef.end()) {
            next = ref->second.open_time + mBarLength;
        } else if (const auto pend = mPending.find(symbol);
                   pend != mPending.end()) {
            next = pend->second.open_time;
        }
        if (!next) {
            continue;
        }
        const auto deadline = *next + mBarLength + mFlushGrace;
        if (!earliest || deadline < *earliest) {
            earliest = deadline;
        }
    }
    return earliest;
}

void KrakenOhlcTracker::OnDisconnect() {
    // What was missed while down is unknown: no quiet bars until the next
    // snapshot gives a fresh reference.
    mPending.clear();
    mRef.clear();
}

class KrakenBarStream::Impl final
    : public std::enable_shared_from_this<KrakenBarStream::Impl> {
   public:
    Impl(std::string url, std::vector<std::string> ws_symbols,
         std::vector<types::Symbol> symbols, types::Timeframe timeframe,
         int interval_minutes, BarCallback callback,
         std::chrono::milliseconds silence_timeout,
         std::chrono::milliseconds flush_grace,
         std::unique_ptr<KrakenQuoteSocket> socket, Clock clock)
        : mUrl(std::move(url)),
          mWsSymbols(std::move(ws_symbols)),
          mTimeframe(timeframe),
          mIntervalMinutes(interval_minutes),
          mSilenceTimeout(silence_timeout),
          mClock(clock ? std::move(clock) : Clock{types::Now}),
          mTracker(std::move(symbols), timeframe, interval_minutes, mClock(),
                   flush_grace),
          mSocket(socket ? std::shared_ptr<KrakenQuoteSocket>(std::move(socket))
                         : std::shared_ptr<KrakenQuoteSocket>(
                               MakeKrakenQuoteSocket())),
          mCallback(std::move(callback)) {}

    ~Impl() {
        if (mWatchdog.joinable()) {
            if (mWatchdog.get_id() == std::this_thread::get_id()) {
                mWatchdog.detach();
            } else {
                mWatchdog.join();
            }
        }
    }

    void Start() {
        auto self_keep = shared_from_this();
        std::shared_ptr<KrakenQuoteSocket> socket;
        {
            std::lock_guard lock(mStateMutex);
            if (mStarted || mStopping || !mSocket) {
                return;
            }
            mStarted = true;
            mStarting = true;
            socket = mSocket;
            mWatchdog = std::thread([self_keep] { self_keep->WatchLoop(); });
            mWatchdogId = mWatchdog.get_id();
        }
        const std::weak_ptr<Impl> weak = weak_from_this();
        socket->Start(mUrl,
                      [weak](KrakenQuoteSocket::Event event,
                             const std::string& text) {
                          if (auto self = weak.lock()) {
                              self->OnEvent(event, text);
                          }
                      });
        socket.reset();
        {
            std::lock_guard lock(mStateMutex);
            mStarting = false;
        }
        mWatchWake.notify_all();
        mTeardownCv.notify_all();
    }

    void Stop() {
        const auto self = std::this_thread::get_id();
        bool on_socket_thread = false;
        {
            std::lock_guard cb_lock(mCallbackMutex);
            mStopped = true;
            on_socket_thread =
                std::ranges::find(mSocketEventThreads, self) !=
                mSocketEventThreads.end();
        }

        std::unique_lock lock(mStateMutex);
        mStopping = true;
        mConnected = false;
        const bool on_watchdog_thread = (self == mWatchdogId);
        const bool reentrant = on_socket_thread || on_watchdog_thread;
        mWatchWake.notify_all();

        if (reentrant) {
            return;
        }

        if (!mExternalStopClaimed) {
            mExternalStopClaimed = true;
            mTeardownCv.wait(lock, [this] { return !mStarting; });
            std::thread watchdog = std::move(mWatchdog);
            auto socket = std::move(mSocket);
            lock.unlock();

            if (watchdog.joinable()) {
                watchdog.join();
            }
            if (socket) {
                socket->Stop();
            }
            BarCallback stale_cb;
            {
                std::unique_lock cb_lock(mCallbackMutex);
                mCallbackDone.wait(cb_lock, [this] {
                    return mActiveEvents == 0 && mActiveCallbacks == 0;
                });
                stale_cb = std::move(mCallback);
            }
            stale_cb = nullptr;

            {
                std::lock_guard done_lock(mStateMutex);
                mTeardownDone = true;
            }
            mTeardownCv.notify_all();
            return;
        }

        mTeardownCv.wait(lock, [this] { return mTeardownDone; });
        std::thread watchdog;
        if (mWatchdog.joinable() && mWatchdog.get_id() != self) {
            watchdog = std::move(mWatchdog);
        }
        lock.unlock();
        if (watchdog.joinable()) {
            watchdog.join();
        }
    }

    std::uint64_t ReconnectCount() const noexcept {
        return mReconnects.load(std::memory_order_relaxed);
    }

   private:
    bool IsStopped() const {
        std::lock_guard lock(mCallbackMutex);
        return mStopped;
    }

    void TouchActivity() {
        mLastActivity.store(
            std::chrono::steady_clock::now().time_since_epoch().count());
    }

    std::string SubscribePayload() const {
        const json request = {{"method", "subscribe"},
                              {"params",
                               {{"channel", "ohlc"},
                                {"symbol", mWsSymbols},
                                {"interval", mIntervalMinutes},
                                {"snapshot", true}}}};
        return request.dump();
    }

    void Dispatch(const types::Symbol& symbol, const types::Bar& bar) {
        BarCallback cb;
        {
            std::lock_guard lock(mCallbackMutex);
            if (mStopped || !mCallback) {
                return;
            }
            cb = mCallback;
            ++mActiveCallbacks;
        }
        CallGuarded("kraken ohlc ws: bar callback", cb, symbol, mTimeframe,
                    bar);
        BarCallback stale;
        {
            std::lock_guard lock(mCallbackMutex);
            --mActiveCallbacks;
            if (mStopped && mActiveEvents == 0 && mActiveCallbacks == 0) {
                stale = std::move(mCallback);
            }
        }
        mCallbackDone.notify_all();
    }

    void OnEvent(KrakenQuoteSocket::Event event, const std::string& text) {
        const auto self = std::this_thread::get_id();
        {
            std::lock_guard lock(mCallbackMutex);
            if (mStopped) {
                return;
            }
            ++mActiveEvents;
            mSocketEventThreads.push_back(self);
        }
        struct EventGuard {
            Impl& stream;
            std::thread::id tid;
            ~EventGuard() {
                BarCallback stale;
                {
                    std::lock_guard lock(stream.mCallbackMutex);
                    const auto it =
                        std::ranges::find(stream.mSocketEventThreads, tid);
                    if (it != stream.mSocketEventThreads.end()) {
                        stream.mSocketEventThreads.erase(it);
                    }
                    --stream.mActiveEvents;
                    if (stream.mStopped && stream.mActiveEvents == 0 &&
                        stream.mActiveCallbacks == 0) {
                        stale = std::move(stream.mCallback);
                    }
                }
                stream.mCallbackDone.notify_all();
                stream.mWatchWake.notify_all();
            }
        } guard{*this, self};

        switch (event) {
            case KrakenQuoteSocket::Event::kOpen: {
                spdlog::info("kraken ohlc ws: connected to {}", mUrl);
                TouchActivity();
                std::shared_ptr<KrakenQuoteSocket> socket;
                {
                    std::lock_guard lock(mStateMutex);
                    if (mStopping) {
                        return;
                    }
                    if (mOpens++ > 0) {
                        mReconnects.fetch_add(1, std::memory_order_relaxed);
                    }
                    mTracker.OnDisconnect();
                    mConnected = true;
                    socket = mSocket;
                }
                mWatchWake.notify_all();
                if (socket) {
                    socket->Send(SubscribePayload());
                }
                break;
            }
            case KrakenQuoteSocket::Event::kMessage:
                TouchActivity();
                OnMessage(text);
                break;
            case KrakenQuoteSocket::Event::kClose: {
                {
                    std::lock_guard lock(mStateMutex);
                    mConnected = false;
                    mTracker.OnDisconnect();
                }
                mWatchWake.notify_all();
                spdlog::warn("kraken ohlc ws: closed ({})", text);
                break;
            }
        }
    }

    void OnMessage(const std::string& text) {
        auto parsed = util::ParseJson(text);
        if (!parsed) {
            spdlog::warn("kraken ohlc ws: unparseable message: {}",
                         parsed.error().message);
            return;
        }
        const json& msg = *parsed;
        if (msg.is_object() && JsonString(msg, "method") == "subscribe") {
            if (!JsonBool(msg, "success", false)) {
                spdlog::error("kraken ohlc ws: subscription rejected: {}",
                              JsonString(msg, "error", "unknown error"));
            }
            return;
        }

        // Held from taking the bars to delivering them, so bars finished here
        // and by the watchdog's flush reach the callback one at a time and in
        // order. Always taken before mStateMutex.
        std::lock_guard dispatch(mDispatchMutex);
        std::vector<std::pair<types::Symbol, types::Bar>> ready;
        bool wake_watch = false;
        {
            std::lock_guard lock(mStateMutex);
            if (mStopping || !mConnected) {
                return;
            }
            const auto now = mClock();
            const auto prev_due = mTracker.EarliestFlushDeadline();
            ready = mTracker.Apply(msg);
            auto due = mTracker.FlushDue(now);
            if (!due.empty()) {
                ready.insert(ready.end(),
                             std::make_move_iterator(due.begin()),
                             std::make_move_iterator(due.end()));
            }
            const auto next_due = mTracker.EarliestFlushDeadline();
            wake_watch = next_due && (!prev_due || *next_due < *prev_due);
        }
        if (wake_watch) {
            mWatchWake.notify_all();
        }
        for (const auto& [symbol, bar] : ready) {
            Dispatch(symbol, bar);
            if (IsStopped()) {
                return;
            }
        }
    }

    void WatchLoop() {
        using SteadyClock = std::chrono::steady_clock;
        std::unique_lock lock(mStateMutex);
        while (!mStopping) {
            if (!mConnected) {
                mWatchWake.wait(lock,
                                [this] { return mStopping || mConnected; });
                continue;
            }
            if (const auto due = mTracker.EarliestFlushDeadline();
                due && mClock() >= *due) {
                // mDispatchMutex comes before mStateMutex, so drop the state
                // lock to take it, then look again: the socket thread may have
                // finished these bars meanwhile.
                lock.unlock();
                {
                    std::lock_guard dispatch(mDispatchMutex);
                    std::vector<std::pair<types::Symbol, types::Bar>> flushed;
                    {
                        std::lock_guard state(mStateMutex);
                        if (!mStopping && mConnected) {
                            flushed = mTracker.FlushDue(mClock());
                        }
                    }
                    for (const auto& [symbol, bar] : flushed) {
                        Dispatch(symbol, bar);
                        if (IsStopped()) {
                            break;
                        }
                    }
                }
                lock.lock();
                continue;
            }

            if (mSilenceTimeout.count() > 0) {
                const auto steady_now = SteadyClock::now();
                const SteadyClock::time_point last{
                    SteadyClock::duration{mLastActivity.load()}};
                if (steady_now >= last + mSilenceTimeout) {
                    mConnected = false;
                    mTracker.OnDisconnect();
                    mLastActivity.store(steady_now.time_since_epoch().count());
                    auto socket = mSocket;
                    lock.unlock();
                    spdlog::warn(
                        "kraken ohlc ws: nothing from Kraken for {} s, not "
                        "even a heartbeat; reconnecting",
                        std::chrono::duration_cast<std::chrono::seconds>(
                            mSilenceTimeout)
                            .count());
                    if (socket) {
                        socket->Close();
                    }
                    lock.lock();
                    continue;
                }
            }

            const auto steady_now = SteadyClock::now();
            std::optional<SteadyClock::time_point> next_wake;
            if (mSilenceTimeout.count() > 0) {
                const SteadyClock::time_point last{
                    SteadyClock::duration{mLastActivity.load()}};
                next_wake = last + mSilenceTimeout;
            }
            if (const auto flush_due = mTracker.EarliestFlushDeadline()) {
                const auto now = mClock();
                const auto rem = *flush_due > now
                                     ? (*flush_due - now)
                                     : types::Timestamp::duration::zero();
                const auto flush_at = steady_now + rem;
                if (!next_wake || flush_at < *next_wake) {
                    next_wake = flush_at;
                }
            }
            if (!next_wake) {
                mWatchWake.wait(lock, [this] {
                    return mStopping || !mConnected ||
                           mTracker.EarliestFlushDeadline().has_value();
                });
            } else {
                mWatchWake.wait_until(lock, *next_wake);
            }
        }

        if (!mExternalStopClaimed) {
            mExternalStopClaimed = true;
            mWatchWake.wait(lock, [this] { return !mStarting; });
            auto socket = std::move(mSocket);
            lock.unlock();

            BarCallback stale_cb;
            {
                std::unique_lock cb_lock(mCallbackMutex);
                mCallbackDone.wait(cb_lock, [this] {
                    return mActiveEvents == 0 && mActiveCallbacks == 0;
                });
                stale_cb = std::move(mCallback);
            }
            stale_cb = nullptr;
            if (socket) {
                socket->Stop();
            }

            lock.lock();
            mTeardownDone = true;
            lock.unlock();
            mTeardownCv.notify_all();
        }
    }

    std::string mUrl;
    std::vector<std::string> mWsSymbols;
    types::Timeframe mTimeframe;
    int mIntervalMinutes;
    std::chrono::milliseconds mSilenceTimeout;
    Clock mClock;

    // Serializes the bar callback across the socket and watchdog threads;
    // taken before mStateMutex, never while holding it.
    std::mutex mDispatchMutex;
    std::mutex mStateMutex;
    std::condition_variable mWatchWake;
    std::condition_variable mTeardownCv;
    bool mStarted = false;
    bool mStarting = false;
    bool mStopping = false;
    bool mConnected = false;
    bool mExternalStopClaimed = false;
    bool mTeardownDone = false;
    std::uint64_t mOpens = 0;
    std::atomic<std::uint64_t> mReconnects{0};
    KrakenOhlcTracker mTracker;
    std::shared_ptr<KrakenQuoteSocket> mSocket;
    std::thread mWatchdog;
    std::thread::id mWatchdogId;
    std::atomic<std::chrono::steady_clock::rep> mLastActivity{0};

    mutable std::mutex mCallbackMutex;
    std::condition_variable mCallbackDone;
    bool mStopped = false;
    std::size_t mActiveEvents = 0;
    std::size_t mActiveCallbacks = 0;
    std::vector<std::thread::id> mSocketEventThreads;
    BarCallback mCallback;
};

KrakenBarStream::KrakenBarStream(
    std::string url, std::vector<std::string> ws_symbols,
    std::vector<types::Symbol> symbols, types::Timeframe timeframe,
    int interval_minutes, BarCallback callback,
    std::chrono::milliseconds silence_timeout,
    std::chrono::milliseconds flush_grace,
    std::unique_ptr<KrakenQuoteSocket> socket, Clock clock)
    : mImpl(std::make_shared<Impl>(
          std::move(url), std::move(ws_symbols), std::move(symbols), timeframe,
          interval_minutes, std::move(callback), silence_timeout, flush_grace,
          std::move(socket), std::move(clock))) {}

KrakenBarStream::~KrakenBarStream() { Stop(); }

void KrakenBarStream::Start() {
    if (mImpl) {
        mImpl->Start();
    }
}

void KrakenBarStream::Stop() {
    if (mImpl) {
        mImpl->Stop();
    }
}

std::uint64_t KrakenBarStream::ReconnectCount() const noexcept {
    return mImpl ? mImpl->ReconnectCount() : 0;
}

}  // namespace kestrel::data
