#include "kestrel/data/schwab_streamer.hpp"

#include <ixwebsocket/IXWebSocket.h>
#include <spdlog/spdlog.h>

#include <algorithm>

#include "kestrel/data/guarded_callback.hpp"
#include "kestrel/data/symbols.hpp"
#include "kestrel/util/json.hpp"

namespace kestrel::data {

using nlohmann::json;
using types::ErrorCategory;
using types::MakeError;

namespace {

// Streamer response and notify codes (Streamer API, Response Codes).
constexpr int kSuccess = 0;
constexpr int kLoginDenied = 3;
constexpr int kCloseConnection = 12;  // another connection took over
constexpr int kStopStreaming = 30;
// How long after a STOP_STREAMING the streamer connects again.
constexpr std::chrono::seconds kStopStreamingReconnect{30};

// Live, every success is code 0; the document also lists 26 to 29 as a SUBS,
// UNSUBS, ADD or VIEW that succeeded.
bool Succeeded(int code) { return code == 0 || (code >= 26 && code <= 29); }

// A price field: 0 is no price.
void ReadPrice(const json& item, const char* field,
               std::optional<types::Decimal>& out) {
    const auto it = item.find(field);
    if (it == item.end() || it->is_null()) {
        return;
    }
    if (auto d = util::JsonDecimal(*it); !d) {
        spdlog::warn("schwab streamer: bad field {}: {}", field,
                     d.error().message);
    } else if (!d->IsZero()) {
        out = *d;
    }
}

void ReadSize(const json& item, const char* field,
              std::optional<types::Decimal>& out) {
    const auto it = item.find(field);
    if (it == item.end() || it->is_null()) {
        return;
    }
    if (auto d = util::JsonDecimal(*it)) {
        out = *d;
    } else {
        spdlog::warn("schwab streamer: bad field {}: {}", field,
                     d.error().message);
    }
}

std::optional<types::Timestamp> ReadTime(const json& item, const char* field) {
    const auto it = item.find(field);
    if (it == item.end() || !it->is_number_integer() ||
        it->get<std::int64_t>() <= 0) {
        return std::nullopt;
    }
    return types::FromEpochMillis(it->get<std::int64_t>());
}

std::string Join(const std::set<std::string>& keys) {
    std::string out;
    for (const auto& key : keys) {
        out += (out.empty() ? "" : ",") + key;
    }
    return out;
}

std::string JsonString(const json& obj, const char* key) {
    const auto it = obj.find(key);
    return it != obj.end() && it->is_string() ? it->get<std::string>()
                                              : std::string();
}

bool JsonBool(const json& obj, const char* key, bool fallback = false) {
    const auto it = obj.find(key);
    return it != obj.end() && it->is_boolean() ? it->get<bool>() : fallback;
}

// The code and message of a response or notify item's content.
std::pair<int, std::string> Outcome(const json& item) {
    const auto content = item.find("content");
    if (content == item.end() || !content->is_object()) {
        return {-1, ""};
    }
    const auto code = content->find("code");
    return {code != content->end() && code->is_number_integer()
                ? code->get<int>()
                : -1,
            JsonString(*content, "msg")};
}

class IxStreamerSocket final : public SchwabStreamerSocket {
   public:
    ~IxStreamerSocket() override { Stop(); }

    void Start(const std::string& url, Handler handler) override {
        mSocket.setUrl(url);
        mSocket.setPingInterval(20);
        mSocket.enableAutomaticReconnection();
        mSocket.setMinWaitBetweenReconnectionRetries(1'000);
        mSocket.setMaxWaitBetweenReconnectionRetries(30'000);
        mSocket.setOnMessageCallback([handler = std::move(handler)](
                                         const ix::WebSocketMessagePtr& m) {
            switch (m->type) {
                case ix::WebSocketMessageType::Open:
                    handler(Event::kOpen, "");
                    break;
                case ix::WebSocketMessageType::Message:
                    handler(Event::kMessage, m->str);
                    break;
                case ix::WebSocketMessageType::Close:
                    handler(Event::kClose, std::to_string(m->closeInfo.code) +
                                               " " + m->closeInfo.reason);
                    break;
                case ix::WebSocketMessageType::Error:
                    spdlog::warn(
                        "schwab streamer: error: {} (retries {}, wait {} "
                        "ms)",
                        m->errorInfo.reason, m->errorInfo.retries,
                        m->errorInfo.wait_time);
                    break;
                default:
                    break;
            }
        });
        mSocket.start();
    }
    void Send(const std::string& text) override { mSocket.send(text); }
    void Close() override { mSocket.close(); }
    void StopReconnecting() override { mSocket.disableAutomaticReconnection(); }
    void Stop() override { mSocket.stop(); }

   private:
    ix::WebSocket mSocket;
};

}  // namespace

types::Result<SchwabStreamerInfo> ParseSchwabStreamerInfo(
    std::string_view body) {
    auto parsed = util::ParseJson(body);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    const json* info = nullptr;
    if (parsed->is_object()) {
        const auto it = parsed->find("streamerInfo");
        if (it != parsed->end() && it->is_array() && !it->empty()) {
            info = &it->front();
        } else if (it != parsed->end() && it->is_object()) {
            info = &*it;
        }
    }
    if (!info || !info->is_object()) {
        return MakeError(ErrorCategory::kParse,
                         "schwab userPreference: no streamerInfo");
    }
    SchwabStreamerInfo out;
    const std::pair<const char*, std::string*> fields[] = {
        {"streamerSocketUrl", &out.socket_url},
        {"schwabClientCustomerId", &out.customer_id},
        {"schwabClientCorrelId", &out.correl_id},
        {"schwabClientChannel", &out.channel},
        {"schwabClientFunctionId", &out.function_id}};
    for (const auto& [name, field] : fields) {
        const auto it = info->find(name);
        if (it == info->end() || !it->is_string() ||
            it->get<std::string>().empty()) {
            return MakeError(
                ErrorCategory::kParse,
                std::string("schwab userPreference: streamerInfo has no ") +
                    name);
        }
        *field = it->get<std::string>();
    }
    return out;
}

std::vector<SchwabKeyedQuote> SchwabLevelOneMerger::Apply(
    const json& content, types::Timestamp received) {
    std::vector<SchwabKeyedQuote> out;
    if (!content.is_array()) {
        return out;
    }
    for (const auto& item : content) {
        const auto key_it = item.is_object() ? item.find("key") : item.end();
        if (!item.is_object() || key_it == item.end() || !key_it->is_string()) {
            continue;
        }
        const std::string key = key_it->get<std::string>();
        if (const auto status = item.find("32");
            status != item.end() && status->is_string() &&
            status->get<std::string>() == "Unknown") {
            if (mUnknown.insert(key).second) {
                spdlog::warn(
                    "schwab streamer: Schwab does not know the symbol {}; no "
                    "quotes for it",
                    key);
            }
            continue;
        }
        if (mUnknown.contains(key)) {
            continue;
        }
        if (JsonBool(item, "delayed", false) && mDelayed.insert(key).second) {
            spdlog::warn(
                "schwab streamer: quotes for {} are delayed or from a subset "
                "of exchanges (not the SIP)",
                key);
        }
        auto symbol = FromSchwabSymbol(key);
        if (!symbol) {
            spdlog::warn("schwab streamer: {}", symbol.error().message);
            continue;
        }
        types::Quote update;
        update.symbol = *symbol;
        update.venue = "schwab";
        update.received_time = received;
        ReadPrice(item, "1", update.bid);
        ReadPrice(item, "2", update.ask);
        ReadPrice(item, "3", update.last);
        ReadSize(item, "4", update.bid_size);
        ReadSize(item, "5", update.ask_size);
        ReadSize(item, "9", update.last_size);
        const auto quote_time = ReadTime(item, "34");
        const auto trade_time = ReadTime(item, "35");
        if (quote_time && trade_time) {
            update.exchange_time = std::max(*quote_time, *trade_time);
        } else {
            update.exchange_time = quote_time ? quote_time : trade_time;
        }
        auto& merged = mState[key];
        merged.MergeFrom(update);
        out.push_back({key, merged});
    }
    return out;
}

void SchwabLevelOneMerger::Reset() {
    // A new connection may answer differently: a symbol unknown or delayed on
    // the last one is tried (and logged) again.
    mState.clear();
    mUnknown.clear();
    mDelayed.clear();
}

std::vector<SchwabKeyedBar> ParseSchwabChartBars(const json& content) {
    std::vector<SchwabKeyedBar> out;
    if (!content.is_array()) {
        return out;
    }
    for (const auto& item : content) {
        if (!item.is_object()) {
            continue;
        }
        const auto key = item.find("key");
        if (key == item.end() || !key->is_string()) {
            continue;
        }
        SchwabKeyedBar keyed;
        keyed.key = key->get<std::string>();
        const std::pair<const char*, types::Decimal*> fields[] = {
            {"2", &keyed.bar.open},
            {"3", &keyed.bar.high},
            {"4", &keyed.bar.low},
            {"5", &keyed.bar.close},
            {"6", &keyed.bar.volume}};
        bool complete = true;
        for (const auto& [field, value] : fields) {
            const auto it = item.find(field);
            auto d = it == item.end() || it->is_null()
                         ? types::Result<types::Decimal>(
                               MakeError(ErrorCategory::kParse, "missing"))
                         : util::JsonDecimal(*it);
            if (!d) {
                spdlog::warn("schwab streamer: {} bar without field {}: {}",
                             keyed.key, field, d.error().message);
                complete = false;
                break;
            }
            *value = *d;
        }
        const auto time = ReadTime(item, "7");
        if (complete && !time) {
            spdlog::warn("schwab streamer: {} bar without a time", keyed.key);
        }
        if (!complete || !time) {
            continue;
        }
        keyed.bar.open_time = *time;
        out.push_back(std::move(keyed));
    }
    return out;
}

SchwabBarAggregator::SchwabBarAggregator(std::chrono::minutes step)
    : mStep(step) {}

std::vector<types::Bar> SchwabBarAggregator::Add(const types::Bar& minute) {
    using namespace std::chrono;
    std::vector<types::Bar> out;
    if (mLast && minute.open_time <= *mLast) {
        return out;
    }
    mLast = minute.open_time;
    if (!mSince) {
        mSince = minute.open_time;
    }
    const auto since_epoch = minute.open_time.time_since_epoch();
    const types::Timestamp start{
        since_epoch -
        since_epoch % duration_cast<types::Timestamp::duration>(mStep)};
    // Only a bar whose every minute could have been seen counts.
    const auto flush = [&] {
        if (mPending && mPending->open_time >= *mSince) {
            out.push_back(*mPending);
        }
        mPending.reset();
    };
    if (mPending && mPending->open_time != start) {
        flush();  // its last minute had no trades
    }
    if (!mPending) {
        mPending = minute;
        mPending->open_time = start;
    } else {
        mPending->high = std::max(mPending->high, minute.high);
        mPending->low = std::min(mPending->low, minute.low);
        mPending->close = minute.close;
        mPending->volume = mPending->volume + minute.volume;
    }
    if (minute.open_time + minutes(1) >= start + mStep) {
        flush();
    }
    return out;
}

void SchwabBarAggregator::Reset() {
    mSince.reset();
    mPending.reset();
}

void SchwabLevelOneMerger::Forget(const std::string& key) {
    mState.erase(key);
    mUnknown.erase(key);
    mDelayed.erase(key);
}

std::vector<SchwabAccountActivity> ParseSchwabAccountActivity(
    const json& content, std::optional<types::Timestamp> event_time,
    types::Timestamp received) {
    std::vector<SchwabAccountActivity> out;
    if (!content.is_array()) {
        return out;
    }
    for (const auto& entry : content) {
        if (!entry.is_object()) {
            continue;
        }
        const auto type_it = entry.find("2");
        const auto data_it = entry.find("3");
        if (type_it == entry.end() && data_it == entry.end()) {
            continue;
        }
        SchwabAccountActivity act;
        if (const auto acc = entry.find("1"); acc != entry.end()) {
            if (acc->is_string()) {
                act.account_number = acc->get<std::string>();
            } else if (acc->is_number_unsigned()) {
                act.account_number = std::to_string(acc->get<std::uint64_t>());
            } else if (acc->is_number_integer()) {
                act.account_number = std::to_string(acc->get<std::int64_t>());
            }
        }
        if (type_it != entry.end() && type_it->is_string()) {
            act.message_type = type_it->get<std::string>();
        }
        if (data_it != entry.end() && !data_it->is_null()) {
            if (data_it->is_string()) {
                act.message_data = data_it->get<std::string>();
            } else {
                act.message_data = data_it->dump();
            }
        }
        act.event_time = event_time;
        act.received_time = received;
        out.push_back(std::move(act));
    }
    return out;
}

namespace {

class ScopedDispatchThread {
   public:
    explicit ScopedDispatchThread(std::atomic<std::thread::id>& slot) noexcept
        : mSlot(slot) {
        mSlot.store(std::this_thread::get_id(), std::memory_order_release);
    }
    ~ScopedDispatchThread() {
        mSlot.store(std::thread::id{}, std::memory_order_release);
    }
    ScopedDispatchThread(const ScopedDispatchThread&) = delete;
    ScopedDispatchThread& operator=(const ScopedDispatchThread&) = delete;

   private:
    std::atomic<std::thread::id>& mSlot;
};

}  // namespace

std::unique_ptr<SchwabStreamerSocket> MakeSchwabStreamerSocket() {
    return std::make_unique<IxStreamerSocket>();
}

// A consumer's handle: stopping it removes the consumer. When Stop() runs
// re-entrantly inside a streamer callback, dropping mStreamer is deferred so
// ~SchwabStreamer() never runs on mDispatchThread while mDispatch is locked.
class SchwabStreamer::ConsumerSubscription final : public Subscription {
   public:
    ConsumerSubscription(std::shared_ptr<SchwabStreamer> streamer,
                         std::uint64_t id, std::uint64_t start_reconnects)
        : mIdentity(streamer.get()),
          mStartReconnects(start_reconnects),
          mStreamer(std::move(streamer)),
          mId(id) {}
    ~ConsumerSubscription() override { Stop(); }

    void Stop() override {
        std::shared_ptr<SchwabStreamer> streamer;
        {
            std::lock_guard lock(mMutex);
            streamer = mStreamer;
        }
        if (!streamer) {
            return;
        }
        const bool deferred = streamer->Remove(mId);
        const std::uint64_t count =
            streamer->ReconnectCount() - mStartReconnects;
        std::lock_guard lock(mMutex);
        if (!mStopped) {
            mStoppedReconnects = count;
            mStopped = true;
        }
        if (!deferred) {
            mStreamer.reset();
        }
    }

    std::uint64_t ReconnectCount() const noexcept override {
        std::lock_guard lock(mMutex);
        if (mStopped || !mStreamer) {
            return mStoppedReconnects;
        }
        return mStreamer->ReconnectCount() - mStartReconnects;
    }

    const void* StreamIdentity() const noexcept override { return mIdentity; }

   private:
    const void* mIdentity;
    const std::uint64_t mStartReconnects;
    mutable std::mutex mMutex;
    std::shared_ptr<SchwabStreamer> mStreamer;
    std::uint64_t mId;
    std::uint64_t mStoppedReconnects = 0;
    bool mStopped = false;
};

std::string_view SchwabStreamer::ServiceName(Service service) {
    switch (service) {
        case Service::kLevelOne:
            return "LEVELONE_EQUITIES";
        case Service::kChart:
            return "CHART_EQUITY";
        case Service::kAccountActivity:
            return "ACCT_ACTIVITY";
    }
    return "LEVELONE_EQUITIES";
}

SchwabStreamer::SchwabStreamer(std::shared_ptr<SchwabApi> api,
                               std::string trader_url,
                               SocketFactory make_socket,
                               std::chrono::milliseconds takeover_reconnect,
                               Clock clock,
                               std::chrono::milliseconds silence_timeout,
                               std::chrono::milliseconds auth_retry)
    : mApi(std::move(api)),
      mTraderUrl(std::move(trader_url)),
      mMakeSocket(std::move(make_socket)),
      mTakeoverReconnect(takeover_reconnect),
      mClock(std::move(clock)),
      mSilenceTimeout(silence_timeout),
      mAuthRetry(auth_retry) {}

SchwabStreamer::~SchwabStreamer() {
    std::unique_ptr<SchwabStreamerSocket> socket;
    std::vector<std::unique_ptr<SchwabStreamerSocket>> retired;
    {
        std::lock_guard lock(mMutex);
        mClosing = true;
        socket = std::move(mSocket);
        retired = std::move(mRetiredSockets);
    }
    mResumeWake.notify_all();
    if (mResumer.joinable()) {
        mResumer.join();
    }
    if (socket) {
        socket->Stop();
    }
    for (auto& old : retired) {
        if (old) {
            old->Stop();
        }
    }
}

void SchwabStreamer::StartSocket() {
    if (!mResumer.joinable()) {
        mResumer = std::thread([this] { ResumeLoop(); });
    }
    mSocket = mMakeSocket();
    mLoggedIn = false;
    mAccountActivitySubscribed = false;
    mDenials = 0;
    const std::uint64_t generation = ++mGeneration;
    mSocket->Start(mInfo->socket_url,
                   [this, generation](SchwabStreamerSocket::Event event,
                                      const std::string& text) {
                       OnEvent(generation, event, text);
                   });
}

void SchwabStreamer::ReconnectAfter(std::chrono::milliseconds delay,
                                    std::string reason) {
    mResumeReason = std::move(reason);
    mLoggedIn = false;
    mAccountActivitySubscribed = false;
    mSocket->StopReconnecting();
    mResumeAt = std::chrono::steady_clock::now() + delay;
    if (!mResumer.joinable()) {
        mResumer = std::thread([this] { ResumeLoop(); });
    }
    mResumeWake.notify_all();
}

void SchwabStreamer::ResumeLoop() {
    using SteadyClock = std::chrono::steady_clock;
    std::string last_token_warn;
    std::unique_lock lock(mMutex);
    while (!mClosing) {
        if (!mRetiredSockets.empty()) {
            auto retired = std::move(mRetiredSockets);
            mRetiredSockets.clear();
            lock.unlock();
            for (auto& old : retired) {
                if (old) {
                    old->Stop();
                }
            }
            lock.lock();
            continue;
        }
        // Due next: a reconnect, or else the silence check of a logged-in
        // connection.
        std::optional<SteadyClock::time_point> deadline = mResumeAt;
        if (!mResumeAt && mSocket && mLoggedIn && !mHalted) {
            deadline = SteadyClock::time_point(
                           SteadyClock::duration(mLastMessage.load())) +
                       mSilenceTimeout;
        }
        if (!deadline) {
            mResumeWake.wait(lock);
            continue;
        }
        const auto now = SteadyClock::now();
        if (now < *deadline) {
            mResumeWake.wait_until(lock, *deadline);
            continue;
        }
        if (!mResumeAt) {
            lock.unlock();
            {
                std::lock_guard dispatch(mDispatch);
                ScopedDispatchThread on_dispatch(mDispatchThread);
                std::vector<std::shared_ptr<Consumer>> down;
                {
                    std::lock_guard guard(mMutex);
                    const auto check_now = SteadyClock::now();
                    if (!mClosing && !mResumeAt && mSocket && mLoggedIn &&
                        !mHalted) {
                        const auto silence_due =
                            SteadyClock::time_point(
                                SteadyClock::duration(mLastMessage.load())) +
                            mSilenceTimeout;
                        if (check_now >= silence_due) {
                            // Not even a heartbeat: the connection is gone
                            // though open.
                            spdlog::warn(
                                "schwab streamer: nothing from Schwab for {} "
                                "s, not even a heartbeat; reconnecting",
                                std::chrono::duration_cast<
                                    std::chrono::seconds>(mSilenceTimeout)
                                    .count());
                            mLoggedIn = false;
                            down = MarkAccountActivityLiveLocked(false);
                            mLastMessage = check_now.time_since_epoch().count();
                            mSocket->Close();  // it reconnects by itself
                        }
                    }
                }
                DeliverAccountActivityLive(down, false);
            }
            lock.lock();
            continue;
        }
        mResumeAt.reset();
        if (!mSocket || mHalted) {
            mAwaitingAuth = false;
            last_token_warn.clear();
            continue;  // nobody is subscribed any more
        }
        if (mAwaitingAuth) {
            const std::uint64_t generation = mGeneration;
            lock.unlock();
            auto token = mApi->Auth().AccessToken();
            lock.lock();
            if (mClosing) {
                break;
            }
            if (!mSocket || mHalted) {
                mAwaitingAuth = false;
                last_token_warn.clear();
                continue;
            }
            if (!Current(generation) || !mAwaitingAuth || mResumeAt) {
                last_token_warn.clear();
                continue;
            }
            if (!token) {
                if (token.error().category != ErrorCategory::kAuth) {
                    if (token.error().message != last_token_warn) {
                        last_token_warn = token.error().message;
                        spdlog::warn(
                            "schwab streamer: no access token yet ({}); "
                            "retrying",
                            last_token_warn);
                    }
                } else {
                    last_token_warn.clear();
                }
                mResumeAt = SteadyClock::now() + mAuthRetry;
                continue;
            }
            mAwaitingAuth = false;
            last_token_warn.clear();
        }
        spdlog::info("schwab streamer: reconnecting after {}", mResumeReason);
        auto old = std::move(mSocket);
        StartSocket();
        // The old socket's thread may be waiting for mMutex.
        lock.unlock();
        old->Stop();
        lock.lock();
    }
}

types::Result<SchwabStreamerInfo> SchwabStreamer::FetchInfo() {
    net::HttpRequest request;
    request.url = mTraderUrl + "/userPreference";
    auto response = mApi->Send(std::move(request));
    if (!response) {
        auto error = response.error();
        error.message = "schwab userPreference: " + error.message;
        return std::unexpected(std::move(error));
    }
    return ParseSchwabStreamerInfo(response->body);
}

types::Result<std::unique_ptr<Subscription>> SchwabStreamer::SubscribeQuotes(
    const std::vector<std::string>& keys, QuoteCallback callback) {
    auto consumer = std::make_shared<Consumer>();
    consumer->service = Service::kLevelOne;
    consumer->keys = {keys.begin(), keys.end()};
    consumer->on_quote = std::move(callback);
    return Add(std::move(consumer));
}

types::Result<std::unique_ptr<Subscription>> SchwabStreamer::SubscribeBars(
    const std::vector<std::string>& keys, types::Timeframe timeframe,
    BarCallback callback) {
    using namespace std::chrono;
    const auto length = types::FixedDuration(timeframe);
    if (!length || *length < minutes(1) || *length % minutes(1) != seconds(0)) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "the Schwab streamer builds bars from 1-minute ones, "
                         "so not " +
                             std::string(types::ToString(timeframe)) + " bars");
    }
    auto consumer = std::make_shared<Consumer>();
    consumer->service = Service::kChart;
    consumer->keys = {keys.begin(), keys.end()};
    consumer->on_bar = std::move(callback);
    consumer->timeframe = timeframe;
    consumer->step = duration_cast<minutes>(*length);
    for (const auto& key : consumer->keys) {
        consumer->aggregators.emplace(key, SchwabBarAggregator(consumer->step));
    }
    return Add(std::move(consumer));
}

types::Result<std::unique_ptr<Subscription>>
SchwabStreamer::SubscribeAccountActivity(AccountActivityCallback callback) {
    if (!callback) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "SubscribeAccountActivity: no callback");
    }
    auto consumer = std::make_shared<Consumer>();
    consumer->service = Service::kAccountActivity;
    consumer->keys = {std::string(kSchwabAccountActivityKey)};
    consumer->on_activity = std::move(callback);
    return Add(std::move(consumer));
}

types::Result<std::unique_ptr<Subscription>> SchwabStreamer::Add(
    std::shared_ptr<Consumer> consumer) {
    // A new connection needs the streamer info, fetched over HTTP (and
    // perhaps a token renewal) without mMutex or mDispatch, so a Stop() of
    // another subscription is not held up behind it. Another Add may connect in
    // the meantime; the info fetched is then not needed.
    const Service service = consumer->service;
    const bool on_dispatch =
        mDispatchThread.load(std::memory_order_acquire) ==
        std::this_thread::get_id();
    std::optional<SchwabStreamerInfo> fetched;
    for (;;) {
        std::unique_lock<std::mutex> dispatch_lock;
        if (service == Service::kAccountActivity && !on_dispatch) {
            dispatch_lock = std::unique_lock<std::mutex>(mDispatch);
        }
        std::optional<ScopedDispatchThread> dispatch_scope;
        if (dispatch_lock.owns_lock()) {
            dispatch_scope.emplace(mDispatchThread);
        }
        bool need_fetch = false;
        bool notify_already_live = false;
        std::shared_ptr<Consumer> added_consumer;
        std::unique_ptr<Subscription> sub;
        {
            std::lock_guard lock(mMutex);
            if (mHalted) {
                return MakeError(ErrorCategory::kRejected,
                                 "the Schwab streamer has stopped: " +
                                     *mHalted);
            }
            if (!mSocket && !fetched) {
                need_fetch = true;
            } else {
                if (!mSocket) {
                    mInfo = std::move(*fetched);
                }
                if (service == Service::kAccountActivity && mLoggedIn &&
                    mAccountActivitySubscribed) {
                    consumer->last_live = true;
                    notify_already_live = true;
                    added_consumer = consumer;
                }
                std::set<std::string> added;
                for (const auto& key : consumer->keys) {
                    if (mKeys[service][key]++ == 0) {
                        added.insert(key);
                    }
                }
                const std::uint64_t id = mNextConsumer++;
                // Copied, not moved: this branch always returns, but the loop
                // reads `consumer` at its top.
                mConsumers.emplace(id, consumer);

                const std::uint64_t start_reconnects =
                    mReconnects.load(std::memory_order_relaxed);
                if (!mSocket) {
                    mSessionOpens = 0;
                    StartSocket();
                } else if (mLoggedIn && !added.empty()) {
                    SendKeys(service,
                             service == Service::kAccountActivity ? "SUBS"
                                                                  : "ADD",
                             added);
                }
                // Before login, OnResponse subscribes to every key wanted.
                sub = std::make_unique<ConsumerSubscription>(
                    shared_from_this(), id, start_reconnects);
            }
        }
        if (!need_fetch) {
            if (notify_already_live) {
                DeliverAccountActivityLive({added_consumer}, true);
            }
            return sub;
        }
        dispatch_scope.reset();
        if (dispatch_lock.owns_lock()) {
            dispatch_lock.unlock();
        }
        auto info = FetchInfo();
        if (!info) {
            return std::unexpected(info.error());
        }
        fetched = std::move(*info);
    }
}

bool SchwabStreamer::Remove(std::uint64_t id) {
    const bool on_dispatch =
        mDispatchThread.load(std::memory_order_acquire) ==
        std::this_thread::get_id();
    std::set<std::string> removed;
    Service service = Service::kLevelOne;
    std::unique_ptr<SchwabStreamerSocket> socket;
    {
        std::lock_guard lock(mMutex);
        const auto it = mConsumers.find(id);
        if (it != mConsumers.end()) {
            it->second->active.store(false, std::memory_order_release);
            service = it->second->service;
            auto& counts = mKeys[service];
            for (const auto& key : it->second->keys) {
                if (--counts[key] == 0) {
                    counts.erase(key);
                    removed.insert(key);
                }
            }
            if (service == Service::kAccountActivity && !removed.empty()) {
                mAccountActivitySubscribed = false;
            }
            mConsumers.erase(it);
            if (mConsumers.empty()) {
                socket = std::move(mSocket);
                mSessionOpens = 0;
                mLoggedIn = false;
                mAccountActivitySubscribed = false;
                mResumeAt.reset();
                mAwaitingAuth = false;
            } else if (mLoggedIn && !removed.empty()) {
                SendKeys(service, "UNSUBS", removed);
            }
        }
    }
    if (on_dispatch) {
        if (service == Service::kLevelOne) {
            for (const auto& key : removed) {
                mMerger.Forget(key);
            }
        }
        if (socket) {
            socket->StopReconnecting();
            socket->Close();
            {
                std::lock_guard lock(mMutex);
                mRetiredSockets.push_back(std::move(socket));
                if (!mClosing && !mResumer.joinable()) {
                    mResumer = std::thread([this] { ResumeLoop(); });
                }
            }
            mResumeWake.notify_all();
        }
        return true;
    }
    // Wait out a dispatch that may still be calling this consumer.
    {
        std::lock_guard dispatch(mDispatch);
        if (service == Service::kLevelOne) {
            for (const auto& key : removed) {
                mMerger.Forget(key);
            }
        }
    }
    if (socket) {
        socket->Stop();
    }
    return false;
}

bool SchwabStreamer::Current(std::uint64_t generation) const {
    return mSocket && generation == mGeneration;
}

void SchwabStreamer::Send(std::string_view service, std::string_view command,
                          json parameters) {
    json request = {{"requestid", std::to_string(mNextRequest++)},
                    {"service", service},
                    {"command", command},
                    {"SchwabClientCustomerId", mInfo->customer_id},
                    {"SchwabClientCorrelId", mInfo->correl_id},
                    {"parameters", std::move(parameters)}};
    mSocket->Send(json{{"requests", json::array({std::move(request)})}}.dump());
}

std::vector<std::shared_ptr<SchwabStreamer::Consumer>>
SchwabStreamer::ConsumersOf(Service service) const {
    std::vector<std::shared_ptr<Consumer>> out;
    for (const auto& [id, consumer] : mConsumers) {
        if (consumer->service == service) {
            out.push_back(consumer);
        }
    }
    return out;
}

std::vector<std::shared_ptr<SchwabStreamer::Consumer>>
SchwabStreamer::MarkAccountActivityLiveLocked(bool live) {
    mAccountActivitySubscribed = live;
    if (live) {
        mAccountActivityWarned = false;
    }
    std::vector<std::shared_ptr<Consumer>> changed;
    for (const auto& consumer : ConsumersOf(Service::kAccountActivity)) {
        if (consumer->last_live != live) {
            consumer->last_live = live;
            changed.push_back(consumer);
        }
    }
    return changed;
}

void SchwabStreamer::DeliverAccountActivityLive(
    const std::vector<std::shared_ptr<Consumer>>& consumers, bool live) {
    if (consumers.empty()) {
        return;
    }
    SchwabAccountActivity notice;
    notice.received_time = mClock();
    notice.live = live;
    for (const auto& consumer : consumers) {
        if (!consumer->active.load(std::memory_order_acquire)) {
            continue;
        }
        CallGuarded("schwab streamer: account activity callback",
                    consumer->on_activity, notice);
    }
}

void SchwabStreamer::SendKeys(Service service, std::string_view command,
                              const std::set<std::string>& keys) {
    json parameters = {{"keys", Join(keys)}};
    if (command != "UNSUBS") {
        parameters["fields"] =
            service == Service::kLevelOne ? kSchwabLevelOneFields
            : service == Service::kChart  ? kSchwabChartFields
                                          : kSchwabAccountActivityFields;
    }
    Send(ServiceName(service), command, std::move(parameters));
}

void SchwabStreamer::Halt(const std::string& reason) {
    mHalted = reason;
    mLoggedIn = false;
    mAccountActivitySubscribed = false;
    mResumeAt.reset();
    mAwaitingAuth = false;
    spdlog::error(
        "schwab streamer: stopped, so no more Schwab quotes or bars: {}",
        reason);
    mSocket->StopReconnecting();
    mSocket->Close();
}

void SchwabStreamer::OnEvent(std::uint64_t generation,
                             SchwabStreamerSocket::Event event,
                             const std::string& text) {
    switch (event) {
        case SchwabStreamerSocket::Event::kOpen:
            OnOpen(generation);
            return;
        case SchwabStreamerSocket::Event::kClose: {
            std::lock_guard dispatch(mDispatch);
            ScopedDispatchThread on_dispatch(mDispatchThread);
            std::vector<std::shared_ptr<Consumer>> down;
            {
                std::lock_guard lock(mMutex);
                if (Current(generation)) {
                    mLoggedIn = false;
                    down = MarkAccountActivityLiveLocked(false);
                    if (!mHalted) {
                        spdlog::warn("schwab streamer: closed ({})", text);
                    }
                }
            }
            DeliverAccountActivityLive(down, false);
            return;
        }
        case SchwabStreamerSocket::Event::kMessage:
            mLastMessage =
                std::chrono::steady_clock::now().time_since_epoch().count();
            break;
    }
    auto parsed = util::ParseJson(text);
    if (!parsed || !parsed->is_object()) {
        spdlog::warn("schwab streamer: unparseable message");
        return;
    }
    const auto each = [&](const char* kind, auto&& handle) {
        const auto items = parsed->find(kind);
        if (items == parsed->end() || !items->is_array()) {
            return;
        }
        for (const auto& item : *items) {
            if (item.is_object()) {
                handle(item);
            }
        }
    };
    each("response", [&](const json& item) { OnResponse(generation, item); });
    each("notify", [&](const json& item) { OnNotify(generation, item); });
    each("data", [&](const json& item) { OnData(generation, item); });
}

void SchwabStreamer::OnOpen(std::uint64_t generation) {
    {
        // Minutes may have been missed since the last connection.
        std::lock_guard dispatch(mDispatch);
        ScopedDispatchThread on_dispatch(mDispatchThread);
        std::vector<std::shared_ptr<Consumer>> was_live;
        bool early_return = false;
        {
            std::lock_guard lock(mMutex);
            if (!Current(generation) || mHalted) {
                return;
            }
            mMerger.Reset();
            for (const auto& consumer : ConsumersOf(Service::kChart)) {
                for (auto& [key, aggregator] : consumer->aggregators) {
                    aggregator.Reset();
                }
            }
            mLoggedIn = false;
            mAccountActivitySubscribed = false;
            for (const auto& consumer :
                 ConsumersOf(Service::kAccountActivity)) {
                if (consumer->last_live == true) {
                    consumer->last_live = false;
                    was_live.push_back(consumer);
                }
            }
            if (mResumeAt || mAwaitingAuth) {
                // A reconnect begun before the wait was set: logging in now
                // would act before the wait is over.
                mSocket->Close();
                early_return = true;
            } else if (mSessionOpens++ > 0) {
                mReconnects.fetch_add(1, std::memory_order_relaxed);
            }
        }
        DeliverAccountActivityLive(was_live, false);
        if (early_return) {
            return;
        }
    }
    // Not under mMutex: a renewal is a request to the token endpoint.
    auto token = mApi->Auth().AccessToken();
    std::lock_guard dispatch(mDispatch);
    ScopedDispatchThread on_dispatch(mDispatchThread);
    std::vector<std::shared_ptr<Consumer>> down;
    {
        std::lock_guard lock(mMutex);
        if (!Current(generation) || mHalted || mResumeAt || mAwaitingAuth) {
            return;
        }
        if (!token) {
            if (token.error().category == ErrorCategory::kAuth) {
                spdlog::error(
                    "schwab streamer: {}; waiting for re-authorization",
                    token.error().message);
                mAwaitingAuth = true;
                down = MarkAccountActivityLiveLocked(false);
                ReconnectAfter(mAuthRetry, "re-authorization");
            } else {
                spdlog::warn(
                    "schwab streamer: no access token to log in with: {}",
                    token.error().message);
                down = MarkAccountActivityLiveLocked(false);
            }
            mSocket->Close();
        } else {
            mLoginToken = *token;
            Send("ADMIN", "LOGIN",
                 {{"Authorization", *token},
                  {"SchwabClientChannel", mInfo->channel},
                  {"SchwabClientFunctionId", mInfo->function_id}});
            return;
        }
    }
    DeliverAccountActivityLive(down, false);
}

void SchwabStreamer::OnResponse(std::uint64_t generation, const json& item) {
    const std::string service = JsonString(item, "service");
    const std::string command = JsonString(item, "command");
    const auto [code, message] = Outcome(item);
    if (service == ServiceName(Service::kAccountActivity)) {
        std::lock_guard dispatch(mDispatch);
        ScopedDispatchThread on_dispatch(mDispatchThread);
        std::vector<std::shared_ptr<Consumer>> live_changed;
        bool live_state = false;
        bool warn_failed = false;
        {
            std::lock_guard lock(mMutex);
            if (!Current(generation) || mHalted) {
                return;
            }
            if (!Succeeded(code)) {
                if (!mAccountActivityWarned) {
                    mAccountActivityWarned = true;
                    warn_failed = true;
                }
                if (!mKeys[Service::kAccountActivity].empty()) {
                    live_state = false;
                    live_changed = MarkAccountActivityLiveLocked(false);
                } else {
                    mAccountActivitySubscribed = false;
                }
            } else if (command == "SUBS") {
                mAccountActivityWarned = false;
                if (!mKeys[Service::kAccountActivity].empty()) {
                    live_state = true;
                    live_changed = MarkAccountActivityLiveLocked(true);
                }
            }
        }
        if (warn_failed) {
            spdlog::warn(
                "schwab streamer: ACCT_ACTIVITY {} failed (code {}: {}); "
                "relying on REST polling",
                command, code, message);
        }
        DeliverAccountActivityLive(live_changed, live_state);
        return;
    }
    std::string denied_token;
    {
        std::lock_guard dispatch(mDispatch);
        ScopedDispatchThread on_dispatch(mDispatchThread);
        std::vector<std::shared_ptr<Consumer>> down;
        {
            std::lock_guard lock(mMutex);
            if (!Current(generation) || mHalted) {
                return;
            }
            if (service != "ADMIN" || command != "LOGIN") {
                if (!Succeeded(code)) {
                    spdlog::error("schwab streamer: {} {} failed: code {}: {}",
                                  service, command, code, message);
                }
                return;
            }
            if (code == kSuccess) {
                spdlog::info("schwab streamer: logged in ({})", message);
                mLoggedIn = true;
                mLastMessage =
                    std::chrono::steady_clock::now().time_since_epoch().count();
                mResumeWake.notify_all();  // the silence check starts
                mDenials = 0;
                for (const Service svc : {Service::kLevelOne, Service::kChart,
                                          Service::kAccountActivity}) {
                    std::set<std::string> keys;
                    for (const auto& [key, count] : mKeys[svc]) {
                        keys.insert(key);
                    }
                    if (!keys.empty()) {
                        SendKeys(svc, "SUBS", keys);
                    }
                }
                return;
            }
            if (code != kLoginDenied || ++mDenials > 1) {
                down = MarkAccountActivityLiveLocked(false);
                Halt("login refused: code " + std::to_string(code) + ": " +
                     message);
            } else {
                spdlog::warn(
                    "schwab streamer: login denied ({}); renewing the access "
                    "token",
                    message);
                denied_token = mLoginToken;
                down = MarkAccountActivityLiveLocked(false);
                mSocket->Close();
            }
        }
        DeliverAccountActivityLive(down, false);
    }
    if (!denied_token.empty()) {
        // Not under mMutex, like any call into SchwabAuth.
        mApi->Auth().Invalidate(denied_token);
    }
}

void SchwabStreamer::OnNotify(std::uint64_t generation, const json& item) {
    if (item.contains("heartbeat")) {
        return;
    }
    const auto [code, message] = Outcome(item);
    std::lock_guard dispatch(mDispatch);
    ScopedDispatchThread on_dispatch(mDispatchThread);
    std::vector<std::shared_ptr<Consumer>> down;
    {
        std::lock_guard lock(mMutex);
        if (!Current(generation) || mHalted) {
            return;
        }
        if (code == kCloseConnection && mTakeoverReconnect.count() == 0) {
            down = MarkAccountActivityLiveLocked(false);
            Halt(
                "another streamer connection for this Schwab user took over (" +
                message +
                "); only one is allowed at a time. To stream here, stop the "
                "other one (another kestrel_app, or thinkorswim) and start "
                "again, or set [schwab] takeover_reconnect_ms to take it back "
                "after a wait");
        } else if (code == kCloseConnection) {
            spdlog::warn(
                "schwab streamer: another streamer connection for this Schwab "
                "user took over ({}); reconnecting in {} s, which takes it "
                "back",
                message,
                std::chrono::duration<double>(mTakeoverReconnect).count());
            down = MarkAccountActivityLiveLocked(false);
            ReconnectAfter(mTakeoverReconnect, "the takeover");
        } else if (code == kStopStreaming) {
            // Not seen live. The connection would stay up and deliver nothing,
            // so close it and connect afresh after a wait (and again if Schwab
            // stops it again).
            spdlog::warn(
                "schwab streamer: Schwab stopped streaming ({}); reconnecting "
                "in {} s",
                message, kStopStreamingReconnect.count());
            down = MarkAccountActivityLiveLocked(false);
            ReconnectAfter(kStopStreamingReconnect, "Schwab stopped streaming");
            mSocket->Close();
        } else {
            spdlog::warn("schwab streamer: notice code {}: {}", code, message);
        }
    }
    DeliverAccountActivityLive(down, false);
}

void SchwabStreamer::OnData(std::uint64_t generation, const json& item) {
    const auto content = item.find("content");
    if (content == item.end()) {
        return;
    }
    const std::string service = JsonString(item, "service");
    if (service == ServiceName(Service::kLevelOne)) {
        OnQuotes(generation, *content);
    } else if (service == ServiceName(Service::kChart)) {
        OnBars(generation, *content);
    } else if (service == ServiceName(Service::kAccountActivity)) {
        OnAccountActivity(generation, item, *content);
    }
}

void SchwabStreamer::OnQuotes(std::uint64_t generation, const json& content) {
    std::lock_guard dispatch(mDispatch);
    ScopedDispatchThread on_dispatch(mDispatchThread);
    const auto quotes = mMerger.Apply(content, mClock());
    if (quotes.empty()) {
        return;
    }
    std::vector<std::shared_ptr<Consumer>> consumers;
    {
        std::lock_guard lock(mMutex);
        if (!Current(generation)) {
            return;
        }
        consumers = ConsumersOf(Service::kLevelOne);
    }
    for (const auto& keyed : quotes) {
        for (const auto& consumer : consumers) {
            if (!consumer->active.load(std::memory_order_acquire) ||
                !consumer->keys.contains(keyed.key)) {
                continue;
            }
            CallGuarded("schwab streamer: quote callback", consumer->on_quote,
                        keyed.quote);
        }
    }
}

void SchwabStreamer::OnBars(std::uint64_t generation, const json& content) {
    const auto minutes = ParseSchwabChartBars(content);
    if (minutes.empty()) {
        return;
    }
    std::lock_guard dispatch(mDispatch);
    ScopedDispatchThread on_dispatch(mDispatchThread);
    std::vector<std::shared_ptr<Consumer>> consumers;
    {
        std::lock_guard lock(mMutex);
        if (!Current(generation)) {
            return;
        }
        consumers = ConsumersOf(Service::kChart);
    }
    for (const auto& keyed : minutes) {
        auto symbol = FromSchwabSymbol(keyed.key);
        if (!symbol) {
            spdlog::warn("schwab streamer: {}", symbol.error().message);
            continue;
        }
        for (const auto& consumer : consumers) {
            if (!consumer->active.load(std::memory_order_acquire)) {
                continue;
            }
            const auto aggregator = consumer->aggregators.find(keyed.key);
            if (aggregator == consumer->aggregators.end()) {
                continue;
            }
            for (const auto& bar : aggregator->second.Add(keyed.bar)) {
                if (!consumer->active.load(std::memory_order_acquire)) {
                    break;
                }
                CallGuarded("schwab streamer: bar callback", consumer->on_bar,
                            *symbol, consumer->timeframe, bar);
            }
        }
    }
}

void SchwabStreamer::OnAccountActivity(std::uint64_t generation,
                                       const json& item, const json& content) {
    const auto received = mClock();
    const auto event_time = ReadTime(item, "timestamp");
    const auto activities =
        ParseSchwabAccountActivity(content, event_time, received);
    if (activities.empty()) {
        return;
    }
    std::lock_guard dispatch(mDispatch);
    ScopedDispatchThread on_dispatch(mDispatchThread);
    for (const auto& activity : activities) {
        std::vector<std::shared_ptr<Consumer>> consumers;
        std::optional<bool> live_notice;
        std::optional<std::string> error_to_warn;
        {
            std::lock_guard lock(mMutex);
            if (!Current(generation) || mHalted) {
                return;
            }
            if (activity.message_type == "SUBSCRIBED") {
                mAccountActivityWarned = false;
                if (!mKeys[Service::kAccountActivity].empty()) {
                    live_notice = true;
                    consumers = MarkAccountActivityLiveLocked(true);
                }
            } else if (activity.message_type == "ERROR") {
                if (!mAccountActivityWarned) {
                    mAccountActivityWarned = true;
                    error_to_warn = activity.message_data.empty()
                                        ? std::string("ERROR")
                                        : activity.message_data;
                }
                if (!mKeys[Service::kAccountActivity].empty()) {
                    live_notice = false;
                    consumers = MarkAccountActivityLiveLocked(false);
                } else {
                    mAccountActivitySubscribed = false;
                }
            } else {
                consumers = ConsumersOf(Service::kAccountActivity);
            }
        }
        if (error_to_warn) {
            spdlog::warn(
                "schwab streamer: ACCT_ACTIVITY error ({}); relying on REST "
                "polling",
                *error_to_warn);
        }
        if (live_notice) {
            DeliverAccountActivityLive(consumers, *live_notice);
            continue;
        }
        if (activity.message_type == "SUBSCRIBED" ||
            activity.message_type == "ERROR") {
            continue;
        }
        for (const auto& consumer : consumers) {
            if (!consumer->active.load(std::memory_order_acquire)) {
                continue;
            }
            CallGuarded("schwab streamer: account activity callback",
                        consumer->on_activity, activity);
        }
    }
}

}  // namespace kestrel::data
