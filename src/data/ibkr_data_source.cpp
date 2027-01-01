#include "kestrel/data/ibkr_data_source.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <charconv>
#include <condition_variable>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kestrel::data {

using types::Decimal;
using types::ErrorCategory;
using types::MakeError;
using types::Result;
using types::Timestamp;

namespace ibkr {

Result<std::string> BarSize(types::Timeframe timeframe) {
    using types::Timeframe;
    switch (timeframe) {
        case Timeframe::kM1:
            return "1 min";
        case Timeframe::kM3:
            return "3 mins";
        case Timeframe::kM5:
            return "5 mins";
        case Timeframe::kM10:
            return "10 mins";
        case Timeframe::kM15:
            return "15 mins";
        case Timeframe::kM30:
            return "30 mins";
        case Timeframe::kH1:
            return "1 hour";
        case Timeframe::kH2:
            return "2 hours";
        case Timeframe::kH4:
            return "4 hours";
        case Timeframe::kH8:
            return "8 hours";
        default:
            return MakeError(ErrorCategory::kUnsupported,
                             "IBKR bars are intraday only here; " +
                                 std::string(types::ToString(timeframe)) +
                                 " is not supported");
    }
}

namespace {

// The shortest decimal text of a double, as a Decimal (prices arrive as
// doubles; 21345.25 must stay 21345.25).
Result<Decimal> FromDouble(double value) {
    std::array<char, 64> text{};
    auto [ptr, ec] = std::to_chars(text.data(), text.data() + text.size(),
                                   value, std::chars_format::fixed);
    if (ec != std::errc()) {
        return MakeError(ErrorCategory::kParse, "IBKR: unprintable price");
    }
    return Decimal::Parse(std::string_view(text.data(), ptr));
}

std::optional<std::chrono::year_month_day> ParseYmd(std::string_view text) {
    if (text.size() < 8) {
        return std::nullopt;
    }
    int y = 0;
    unsigned m = 0;
    unsigned d = 0;
    const char* p = text.data();
    if (std::from_chars(p, p + 4, y).ec != std::errc() ||
        std::from_chars(p + 4, p + 6, m).ec != std::errc() ||
        std::from_chars(p + 6, p + 8, d).ec != std::errc()) {
        return std::nullopt;
    }
    const std::chrono::year_month_day ymd{std::chrono::year(y),
                                          std::chrono::month(m),
                                          std::chrono::day(d)};
    if (!ymd.ok()) {
        return std::nullopt;
    }
    return ymd;
}

// A contract's last trading day, from whichever field the gateway filled.
std::optional<std::chrono::year_month_day> LastTradeDate(
    const ContractData& data) {
    for (const auto* text : {&data.contract.last_trade_date,
                             &data.contract.last_trade_date_or_contract_month,
                             &data.details.real_expiration_date}) {
        if (text->size() >= 8) {
            if (auto ymd = ParseYmd(*text)) {
                return ymd;
            }
        }
    }
    return std::nullopt;
}

}  // namespace

Result<types::Bar> ToBar(const HistoricalBar& bar) {
    const std::string_view date = bar.date;
    std::int64_t seconds = 0;
    auto [ptr, ec] =
        std::from_chars(date.data(), date.data() + date.size(), seconds);
    // A daily bar's date is "YYYYMMDD" (8 digits); intraday ones are epoch
    // seconds (10 digits for any date this century).
    if (ec != std::errc() || ptr != date.data() + date.size() ||
        date.size() <= 8) {
        return MakeError(ErrorCategory::kParse,
                         "IBKR: bar time '" + bar.date +
                             "' is not epoch seconds");
    }
    types::Bar out;
    out.open_time = Timestamp(std::chrono::seconds(seconds));
    auto open = FromDouble(bar.open);
    auto high = FromDouble(bar.high);
    auto low = FromDouble(bar.low);
    auto close = FromDouble(bar.close);
    if (!open || !high || !low || !close) {
        return MakeError(ErrorCategory::kParse, "IBKR: bad bar price");
    }
    out.open = *open;
    out.high = *high;
    out.low = *low;
    out.close = *close;
    auto volume = Decimal::Parse(bar.volume.empty() ? "0" : bar.volume);
    out.volume = volume && !volume->IsNegative() ? volume->Normalized()
                                                 : Decimal();
    return out;
}

Result<std::size_t> PickFrontContract(
    const std::vector<ContractData>& candidates,
    std::chrono::year_month_day today, int roll_days) {
    using std::chrono::days;
    using std::chrono::sys_days;
    std::optional<std::size_t> best;
    std::chrono::year_month_day best_date{};
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        auto last = LastTradeDate(candidates[i]);
        if (!last) {
            continue;
        }
        if (sys_days(*last) - days(roll_days) <= sys_days(today)) {
            continue;  // expired, or inside its roll window
        }
        // The same date twice (two listings): the lower conId, so the
        // choice does not depend on the gateway's order.
        if (!best || sys_days(*last) < sys_days(best_date) ||
            (*last == best_date && candidates[i].contract.con_id <
                                       candidates[*best].contract.con_id)) {
            best = i;
            best_date = *last;
        }
    }
    if (!best) {
        return MakeError(ErrorCategory::kNotFound,
                         "IBKR: no contract expires more than " +
                             std::to_string(roll_days) + " days from now");
    }
    return *best;
}

}  // namespace ibkr

// --- Core ------------------------------------------------------------------

struct IbkrDataSource::Core {
    explicit Core(Options o)
        : options(std::move(o)),
          hours(std::make_shared<const types::MarketHours>(
              std::make_shared<const types::UsEquityCalendar>(),
              options.extended_hours)) {}

    Options options;
    std::shared_ptr<const types::MarketHours> hours;

    // Whether the bar opening at `open` is kept. With regular hours only,
    // IBKR's bars for CME futures run to 17:00 New York (and past an early
    // close), while Hours() is the 09:30-16:00 session the strategies trade:
    // bars opening outside it are dropped, so a strategy's bars and its
    // session agree. With extended hours every bar is kept.
    bool KeepsBar(Timestamp open) const {
        return options.extended_hours || hours->IsOpen(open);
    }

    std::mutex session_mutex;
    std::shared_ptr<ibkr::Session> session;

    std::mutex contracts_mutex;
    std::unordered_map<types::Symbol, ResolvedContract> contracts;

    std::mutex pacing_mutex;
    std::deque<std::chrono::steady_clock::time_point> history_requests;

    // The connected session, connecting (or reconnecting) if needed.
    Result<std::shared_ptr<ibkr::Session>> EnsureSession() {
        std::lock_guard lock(session_mutex);
        if (session && session->Connected()) {
            return session;
        }
        session.reset();
        auto connected = ibkr::Session::Connect(options.session);
        if (!connected) {
            return std::unexpected(connected.error());
        }
        std::shared_ptr<ibkr::Session> fresh(std::move(*connected));
        if (options.market_data_type != ibkr::MarketDataType::kLive) {
            if (auto ok = fresh->Send(
                    ibkr::out::kRequestMarketDataType,
                    ibkr::EncodeMarketDataTypeRequest(options.market_data_type));
                !ok) {
                return std::unexpected(ok.error());
            }
        }
        spdlog::info("ibkr: connected to {}:{} (API version {})",
                     options.session.host, options.session.port,
                     fresh->ServerVersion());
        session = fresh;
        return fresh;
    }

    void CloseSession() {
        std::shared_ptr<ibkr::Session> old;
        {
            std::lock_guard lock(session_mutex);
            old.swap(session);
        }
        if (old) {
            old->Close();
        }
    }

    // Closes `stale` if it is still the current session, so the next
    // EnsureSession connects again.
    void CloseIfCurrent(const std::shared_ptr<ibkr::Session>& stale) {
        {
            std::lock_guard lock(session_mutex);
            if (session != stale) {
                return;
            }
            session.reset();
        }
        stale->Close();
    }

    // After a request timed out: a gateway that is connected but frozen
    // (its socket still open, so keepalive cannot tell) does not answer a
    // ping either, and its session is closed so the next request reconnects.
    void CheckAlive(const std::shared_ptr<ibkr::Session>& checked) {
        const auto timeout = std::min<std::chrono::milliseconds>(
            std::chrono::seconds(5), options.request_timeout);
        if (auto ok = checked->Ping(timeout); !ok) {
            spdlog::warn("ibkr: {}; reconnecting", ok.error().message);
            CloseIfCurrent(checked);
        }
    }

    // Waits as IBKR's historical data pacing requires before one more
    // request. Returns false, without waiting it out, once `stopping`
    // (if given) says so.
    bool PaceHistory(const std::function<bool()>& stopping = {}) {
        using SteadyClock = std::chrono::steady_clock;
        std::unique_lock lock(pacing_mutex);
        while (true) {
            const auto now = SteadyClock::now();
            while (!history_requests.empty() &&
                   now - history_requests.front() >= options.history_window) {
                history_requests.pop_front();
            }
            std::chrono::milliseconds wait{0};
            if (static_cast<int>(history_requests.size()) >=
                options.history_requests_per_window) {
                wait = std::chrono::ceil<std::chrono::milliseconds>(
                    history_requests.front() + options.history_window - now);
            } else if (!history_requests.empty()) {
                wait = std::max(
                    wait, std::chrono::ceil<std::chrono::milliseconds>(
                              history_requests.back() +
                              options.history_spacing - now));
            }
            if (wait.count() <= 0) {
                history_requests.push_back(now);
                return true;
            }
            lock.unlock();
            if (stopping) {
                if (stopping()) {
                    return false;
                }
                wait = std::min(wait, std::chrono::milliseconds(200));
            }
            options.sleep(wait);
            lock.lock();
        }
    }

    Result<ResolvedContract> Resolve(const types::Symbol& symbol) {
        const auto today = hours->DateAt(options.clock());
        {
            std::lock_guard lock(contracts_mutex);
            if (auto it = contracts.find(symbol); it != contracts.end()) {
                const auto& c = it->second;
                using std::chrono::days;
                using std::chrono::sys_days;
                if (options.sec_type != "FUT" ||
                    sys_days(c.last_trade_date) -
                            days(options.roll_days_before_expiry) >
                        sys_days(today)) {
                    return c;
                }
            }
        }
        auto session = EnsureSession();
        if (!session) {
            return std::unexpected(session.error());
        }
        ibkr::Contract query;
        query.symbol = symbol;
        query.sec_type = options.sec_type;
        query.exchange = options.exchange;
        query.currency = options.currency;
        auto found = (*session)->RequestContractDetails(
            query, options.request_timeout);
        if (!found) {
            if (found.error().category == ErrorCategory::kTimeout) {
                CheckAlive(*session);
            }
            return std::unexpected(found.error());
        }
        // Other listings can share the symbol (for some roots, Trade at
        // Settlement contracts under another trading class): keep the
        // outright, whose trading class is the symbol, when there is one.
        if (std::ranges::any_of(*found, [&](const ibkr::ContractData& d) {
                return d.contract.trading_class == symbol;
            })) {
            std::erase_if(*found, [&](const ibkr::ContractData& d) {
                return d.contract.trading_class != symbol;
            });
        }
        std::size_t index = 0;
        if (options.sec_type == "FUT") {
            auto pick = ibkr::PickFrontContract(
                *found, today, options.roll_days_before_expiry);
            if (!pick) {
                return MakeError(ErrorCategory::kNotFound,
                                 pick.error().message + " for " + symbol);
            }
            index = *pick;
        }
        const auto& data = (*found)[index];
        ResolvedContract resolved;
        resolved.contract = data.contract;
        resolved.contract.exchange = options.exchange;
        resolved.details = data.details;
        if (auto last = ibkr::LastTradeDate(data)) {
            resolved.last_trade_date = *last;
        }
        auto tick = Decimal::Parse(data.details.min_tick);
        if (!tick || tick->Sign() <= 0) {
            return MakeError(ErrorCategory::kParse,
                             "IBKR: contract " + data.contract.local_symbol +
                                 " has no usable minimum tick");
        }
        resolved.tick_size = tick->Normalized();
        spdlog::info("ibkr: {} trades as {} (conId {}, last trade {})",
                     symbol, data.contract.local_symbol, data.contract.con_id,
                     std::format("{}", resolved.last_trade_date));
        std::lock_guard lock(contracts_mutex);
        contracts[symbol] = resolved;
        return resolved;
    }

    // The contract to put in a market data request: by id, with what
    // identifies it too. The gateway checks a request against the security
    // type it carries (an id alone fails market data with error 321).
    static ibkr::Contract RequestContract(const ResolvedContract& resolved) {
        const auto& found = resolved.contract;
        ibkr::Contract c;
        c.con_id = found.con_id;
        c.symbol = found.symbol;
        c.sec_type = found.sec_type;
        c.last_trade_date_or_contract_month =
            found.last_trade_date_or_contract_month;
        c.multiplier = found.multiplier;
        c.exchange = found.exchange;
        c.currency = found.currency;
        c.local_symbol = found.local_symbol;
        c.trading_class = found.trading_class;
        return c;
    }
};

namespace {

using Core = IbkrDataSource::Core;

// A subscription that ends this soon after it started counts as a failed
// attempt, so the next one waits out the backoff.
constexpr auto kHealthySubscription = std::chrono::seconds(60);
// How soon a roll check whose lookup failed is tried again.
constexpr auto kRollRetry = std::chrono::seconds(60);

// Runs a stream's subscribe-and-wait loop on its own thread. It subscribes
// again, with backoff, when the session drops or the gateway ends a
// subscription, and at once when a symbol rolls to its next contract.
// Callbacks run on this thread too, with no lock held: reply handlers on the
// connection's reader thread only queue them (Deliver), so a callback may
// call back into the data source.
class StreamBase : public Subscription {
   public:
    StreamBase(std::shared_ptr<Core> core, std::vector<types::Symbol> symbols)
        : mCore(std::move(core)), mSymbols(std::move(symbols)) {}

    ~StreamBase() override = default;

    void Stop() override {
        {
            std::lock_guard lock(mMutex);
            if (mStopping) {
                return;
            }
            mStopping = true;
        }
        mCv.notify_all();
        if (mThread.joinable()) {
            mThread.join();
        }
    }

    std::uint64_t ReconnectCount() const noexcept override {
        return mReconnects.load();
    }

   protected:
    void Start() { mThread = std::thread([this] { Run(); }); }

    // Sends one request per contract (`contracts[i]` is `mSymbols[i]`'s) on
    // `session`, registering handlers made by MakeHandlers(..., generation).
    // Appends each id to `sent` as it is sent, so a failure part way is
    // cancelled too.
    virtual Result<void> Subscribe(
        ibkr::Session& session,
        const std::vector<IbkrDataSource::ResolvedContract>& contracts,
        std::uint64_t generation, std::vector<std::int32_t>& sent) = 0;
    virtual int CancelMessageId() const = 0;
    virtual std::string CancelBody(std::int32_t req_id) const = 0;
    // Called every options.stream_tick while subscribed, on the stream
    // thread.
    virtual void Tick() {}
    // The subscription ended: forget its per-request state.
    virtual void Reset() {}
    // A notice naming request `id` (on the reader thread; logged already).
    virtual void OnNotice(std::int32_t /*id*/, const ibkr::ErrorMessage& /*e*/) {}
    // The gateway lost touch with IBKR (1100) or has it back with request
    // `id` kept (1102), on the reader thread. True ends the subscription, so
    // it is asked for again.
    virtual bool OnConnection(std::int32_t /*id*/,
                              const ibkr::ErrorMessage& /*e*/) {
        return false;
    }
    virtual std::string_view Kind() const = 0;
    // How long after sending a subscription the same requests may be sent
    // again (IBKR refuses identical historical requests within 15 s).
    virtual std::chrono::milliseconds ResendGap() const {
        return std::chrono::milliseconds(0);
    }

    // Queues `event` (a callback) to run on the stream thread.
    void Deliver(std::function<void()> event) {
        {
            std::lock_guard lock(mMutex);
            mEvents.push_back(std::move(event));
        }
        mCv.notify_all();
    }

    bool Stopping() {
        std::lock_guard lock(mMutex);
        return mStopping;
    }

    // Handlers for one request of subscription `generation`: an error on the
    // request or a dropped session ends the subscription.
    ibkr::Session::Handlers MakeHandlers(
        std::int32_t id, const types::Symbol& symbol, std::uint64_t generation,
        std::function<void(const ibkr::Message&)> on_message) {
        return ibkr::Session::Handlers{
            .on_message = std::move(on_message),
            .on_error =
                [this, symbol, generation](const ibkr::ErrorMessage& e) {
                    spdlog::warn("ibkr {} {}: {}", Kind(), symbol,
                                 ibkr::ToError(e).message);
                    NoteEnded(generation);
                },
            .on_disconnect =
                [this, generation](const types::Error&) {
                    NoteEnded(generation);
                },
            .on_notice = [this,
                          id](const ibkr::ErrorMessage& e) { OnNotice(id, e); },
            .on_connection =
                [this, id, generation](const ibkr::ErrorMessage& e) {
                    if (OnConnection(id, e)) {
                        NoteEnded(generation);
                    }
                },
        };
    }

    std::shared_ptr<Core> mCore;
    std::vector<types::Symbol> mSymbols;

   private:
    // A late callback from an earlier subscription is ignored.
    void NoteEnded(std::uint64_t generation) {
        {
            std::lock_guard lock(mMutex);
            if (generation != mGeneration) {
                return;
            }
            mEnded = true;
        }
        mCv.notify_all();
    }

    // Unregisters the requests and tells the gateway to stop them (a send
    // on a closed session just fails).
    void Cancel(ibkr::Session& session, const std::vector<std::int32_t>& ids) {
        for (auto id : ids) {
            session.Unregister(id);
            if (auto ok = session.Send(CancelMessageId(), CancelBody(id));
                !ok) {
                spdlog::debug("ibkr {}: cancel: {}", Kind(),
                              ok.error().message);
            }
        }
    }

    // Whether a symbol now resolves to another contract than the one
    // subscribed; nullopt when a lookup failed.
    std::optional<bool> Rolled(
        const std::vector<IbkrDataSource::ResolvedContract>& contracts) {
        for (std::size_t i = 0; i < mSymbols.size(); ++i) {
            auto now = mCore->Resolve(mSymbols[i]);
            if (!now) {
                spdlog::warn("ibkr {}: checking {}'s contract: {}", Kind(),
                             mSymbols[i], now.error().message);
                return std::nullopt;
            }
            if (now->contract.con_id != contracts[i].contract.con_id) {
                spdlog::info("ibkr {}: {} rolls from {} to {}", Kind(),
                             mSymbols[i], contracts[i].contract.local_symbol,
                             now->contract.local_symbol);
                return true;
            }
        }
        return false;
    }

    // The backoff after `failures` failures (none for 0), and at least
    // until ResendGap has passed since `last_sent`.
    std::chrono::milliseconds RetryDelay(
        int failures, std::chrono::steady_clock::time_point last_sent) const {
        auto delay = failures > 0
                         ? util::BackoffDelay(mCore->options.reconnect, failures)
                         : std::chrono::milliseconds(0);
        if (last_sent != std::chrono::steady_clock::time_point::min()) {
            const auto gap_left = std::chrono::ceil<std::chrono::milliseconds>(
                last_sent + ResendGap() - std::chrono::steady_clock::now());
            delay = std::max(delay, gap_left);
        }
        return delay;
    }

    // Runs the callbacks queued so far.
    void DeliverQueued() {
        std::vector<std::function<void()>> events;
        {
            std::lock_guard lock(mMutex);
            events = std::exchange(mEvents, {});
        }
        for (auto& event : events) {
            event();
        }
    }

    // Waits `delay` or until Stop.
    void Pause(std::chrono::milliseconds delay) {
        std::unique_lock lock(mMutex);
        mCv.wait_for(lock, delay, [&] { return mStopping; });
    }

    void Run() {
        int failures = 0;
        bool subscribed_once = false;
        bool rolled = false;
        auto last_sent = std::chrono::steady_clock::time_point::min();
        while (true) {
            std::uint64_t generation = 0;
            {
                std::lock_guard lock(mMutex);
                if (mStopping) {
                    return;
                }
                mEnded = false;
                generation = ++mGeneration;
            }
            // The date the contracts are resolved for, taken first: if it
            // changes while subscribing, the roll is checked at once.
            const auto resolved_date =
                mCore->hours->DateAt(mCore->options.clock());
            std::shared_ptr<ibkr::Session> session;
            std::vector<std::int32_t> sent;
            std::vector<IbkrDataSource::ResolvedContract> contracts;
            auto subscribed = [&]() -> Result<void> {
                auto ensured = mCore->EnsureSession();
                if (!ensured) {
                    return std::unexpected(ensured.error());
                }
                session = *ensured;
                // Every contract first, so a symbol that fails to resolve
                // leaves nothing subscribed.
                for (const auto& symbol : mSymbols) {
                    auto resolved = mCore->Resolve(symbol);
                    if (!resolved) {
                        return std::unexpected(resolved.error());
                    }
                    contracts.push_back(std::move(*resolved));
                }
                return Subscribe(*session, contracts, generation, sent);
            }();
            if (!sent.empty()) {
                last_sent = std::chrono::steady_clock::now();
            }
            if (!subscribed) {
                if (session) {
                    Cancel(*session, sent);
                }
                if (Stopping()) {
                    return;
                }
                DeliverQueued();  // what arrived before the failure, in order
                Reset();
                ++failures;
                const auto delay = RetryDelay(failures, last_sent);
                spdlog::warn("ibkr {}: {}; retrying in {} ms", Kind(),
                             subscribed.error().message, delay.count());
                Pause(delay);
                continue;
            }
            if (subscribed_once && !rolled) {
                mReconnects.fetch_add(1);
            }
            subscribed_once = true;
            rolled = false;
            const auto since = std::chrono::steady_clock::now();
            auto checked_date = resolved_date;
            auto roll_retry_at = std::chrono::steady_clock::time_point::min();
            bool stopping = false;
            {
                auto next_tick = std::chrono::steady_clock::now() +
                                 mCore->options.stream_tick;
                std::unique_lock lock(mMutex);
                while (!mStopping && !mEnded && !rolled) {
                    mCv.wait_until(lock, next_tick, [&] {
                        return mStopping || mEnded || !mEvents.empty();
                    });
                    if (mStopping || mEnded) {
                        break;
                    }
                    auto events = std::exchange(mEvents, {});
                    lock.unlock();
                    for (auto& event : events) {
                        if (Stopping()) {
                            break;  // Stop: no more callbacks
                        }
                        event();
                    }
                    if (Stopping() ||
                        std::chrono::steady_clock::now() < next_tick) {
                        lock.lock();
                        continue;
                    }
                    next_tick = std::chrono::steady_clock::now() +
                                mCore->options.stream_tick;
                    Tick();
                    // The roll is by date: look again when the date changes,
                    // and a minute later if the lookup failed (it can block
                    // for request_timeout, delaying Tick and Stop).
                    const auto today =
                        mCore->hours->DateAt(mCore->options.clock());
                    const auto steady = std::chrono::steady_clock::now();
                    if (today != checked_date && steady >= roll_retry_at) {
                        if (auto r = Rolled(contracts)) {
                            checked_date = today;
                            rolled = *r;
                        } else {
                            roll_retry_at = steady + kRollRetry;
                        }
                    }
                    lock.lock();
                }
                stopping = mStopping;
            }
            Cancel(*session, sent);
            if (stopping) {
                return;
            }
            DeliverQueued();  // what arrived before the end, in order
            Reset();
            if (rolled) {
                // The symbols that did not roll are asked for again as they
                // were: wait out the resend gap.
                failures = 0;
                Pause(RetryDelay(0, last_sent));
                continue;
            }
            if (std::chrono::steady_clock::now() - since >=
                    kHealthySubscription &&
                RetryDelay(0, last_sent).count() == 0) {
                failures = 0;
                spdlog::warn("ibkr {}: subscription ended; subscribing again",
                             Kind());
                continue;
            }
            ++failures;
            const auto delay = RetryDelay(failures, last_sent);
            spdlog::warn(
                "ibkr {}: subscription ended; subscribing again in {} ms",
                Kind(), delay.count());
            Pause(delay);
        }
    }

    std::mutex mMutex;
    std::condition_variable mCv;
    bool mStopping = false;
    bool mEnded = false;
    std::uint64_t mGeneration = 0;
    std::vector<std::function<void()>> mEvents;
    std::atomic<std::uint64_t> mReconnects{0};
    std::thread mThread;
};

class BarStream final : public StreamBase {
   public:
    BarStream(std::shared_ptr<Core> core, std::vector<types::Symbol> symbols,
              types::Timeframe timeframe, std::string bar_size,
              BarCallback callback)
        : StreamBase(std::move(core), std::move(symbols)),
          mTimeframe(timeframe),
          mInterval(*types::FixedDuration(timeframe)),
          mBarSize(std::move(bar_size)),
          mCallback(std::move(callback)),
          mStartedAt(mCore->options.clock()) {
        Start();
    }

    ~BarStream() override { Stop(); }

   private:
    struct State {
        types::Symbol symbol;
        std::optional<types::Bar> forming;
        // The newest bar delivered, kept across subscriptions (mLastEmitted).
        std::optional<Timestamp> last_emitted;
        // The initial history is over (its end, or the first update).
        bool history_seen = false;
        // The gateway said its bars are delayed (notice 2188: no market data
        // subscription): none are delivered, stale and cut short as they are.
        bool delayed = false;
        // The gateway lost touch with IBKR (error 1100): what this request
        // says from then on may be cut short, so it is ignored.
        bool lost = false;
    };

    std::string_view Kind() const override { return "bars"; }
    std::chrono::milliseconds ResendGap() const override {
        return mCore->options.history_resend_gap;
    }
    int CancelMessageId() const override {
        return ibkr::out::kCancelHistoricalData;
    }
    std::string CancelBody(std::int32_t id) const override {
        return ibkr::EncodeCancelHistoricalData(id);
    }

    Result<void> Subscribe(
        ibkr::Session& session,
        const std::vector<IbkrDataSource::ResolvedContract>& contracts,
        std::uint64_t generation, std::vector<std::int32_t>& sent) override {
        for (std::size_t i = 0; i < mSymbols.size(); ++i) {
            const auto& symbol = mSymbols[i];
            ibkr::HistoricalDataRequest request;
            request.req_id = session.NextRequestId();
            request.contract = Core::RequestContract(contracts[i]);
            request.end_date_time = "";
            request.bar_size = mBarSize;
            request.duration = "1 D";
            request.use_rth = !mCore->options.extended_hours;
            request.keep_up_to_date = true;
            {
                std::lock_guard lock(mStateMutex);
                std::optional<Timestamp> last;
                if (auto it = mLastEmitted.find(symbol);
                    it != mLastEmitted.end()) {
                    last = it->second;
                }
                mStates[request.req_id] = State{symbol, {}, last};
            }
            if (!mCore->PaceHistory([this] { return Stopping(); })) {
                return MakeError(ErrorCategory::kInternal, "IBKR: stopped");
            }
            const auto id = request.req_id;
            session.Register(id, MakeHandlers(id, symbol, generation,
                                              [this, id](const ibkr::Message& m) {
                                                  OnMessage(id, m);
                                              }));
            sent.push_back(id);
            if (auto ok = session.Send(ibkr::out::kRequestHistoricalData,
                                       ibkr::EncodeHistoricalDataRequest(
                                           request));
                !ok) {
                return std::unexpected(ok.error());
            }
        }
        return {};
    }

    void OnNotice(std::int32_t id, const ibkr::ErrorMessage& e) override {
        if (e.code != 2188) {
            return;
        }
        std::lock_guard lock(mStateMutex);
        auto it = mStates.find(id);
        if (it == mStates.end() || it->second.delayed) {
            return;
        }
        it->second.delayed = true;
        it->second.forming.reset();
        spdlog::warn("ibkr bars {}: the gateway's bars are delayed (no market "
                     "data subscription): none will be delivered",
                     it->second.symbol);
    }

    // The bar forming when the connection was lost is missing its trades
    // since, so it must not be delivered as closed by the clock (Tick). Once
    // IBKR is back the bars are asked for again: the history that answers
    // has it whole, and any that closed meanwhile.
    bool OnConnection(std::int32_t id, const ibkr::ErrorMessage& e) override {
        std::lock_guard lock(mStateMutex);
        const auto it = mStates.find(id);
        if (it == mStates.end()) {
            return false;
        }
        it->second.lost = true;
        it->second.forming.reset();
        return e.code == 1102;
    }

    void OnMessage(std::int32_t id, const ibkr::Message& m) {
        const auto now = mCore->options.clock();
        std::lock_guard lock(mStateMutex);
        auto it = mStates.find(id);
        if (it == mStates.end() || it->second.delayed || it->second.lost) {
            return;
        }
        State& state = it->second;
        if (m.id == ibkr::in::kHistoricalData) {
            auto data = ibkr::DecodeHistoricalData(m.payload);
            if (!data) {
                spdlog::warn("ibkr bars: {}", data.error().message);
                return;
            }
            // The initial history (in one frame or more, until its end).
            // The bars in it that closed after the last one delivered, or
            // before any, after the stream started, are delivered: a gap in
            // the connection, or the time it took to subscribe, loses no bar.
            // Bars that closed before the stream started are the caller's
            // backfill. Its last bar may be the one still forming.
            if (state.history_seen) {
                return;
            }
            std::map<Timestamp, types::Bar> closed;
            for (const auto& raw : data->bars) {
                auto bar = ibkr::ToBar(raw);
                if (!bar) {
                    continue;
                }
                if (bar->open_time + mInterval > now) {
                    state.forming = *bar;
                } else if (Undelivered(state, bar->open_time)) {
                    closed[bar->open_time] = *bar;
                }
            }
            // Emit delivers state.forming: keep the bar still forming aside.
            const auto still_forming = std::exchange(state.forming, {});
            for (auto& [open, bar] : closed) {
                state.forming = bar;
                Emit(state);
            }
            state.forming = still_forming;
            if (state.forming && state.last_emitted &&
                state.forming->open_time <= *state.last_emitted) {
                state.forming.reset();
            }
            return;
        }
        if (m.id == ibkr::in::kHistoricalDataEnd) {
            state.history_seen = true;
            return;
        }
        if (m.id != ibkr::in::kHistoricalDataUpdate) {
            return;
        }
        state.history_seen = true;
        auto update = ibkr::DecodeHistoricalDataUpdate(m.payload);
        if (!update) {
            spdlog::warn("ibkr bars: {}", update.error().message);
            return;
        }
        auto bar = ibkr::ToBar(update->bar);
        if (!bar) {
            spdlog::warn("ibkr bars: {}", bar.error().message);
            return;
        }
        if (!Undelivered(state, bar->open_time)) {
            return;  // a late update to a bar delivered, or the backfill's
        }
        if (!state.forming || bar->open_time == state.forming->open_time) {
            state.forming = *bar;
            return;
        }
        if (bar->open_time < state.forming->open_time) {
            return;
        }
        Emit(state);  // the next bar has begun: the forming one is closed
        state.forming = *bar;
    }

    void Tick() override {
        const auto now = mCore->options.clock();
        std::lock_guard lock(mStateMutex);
        for (auto& [id, state] : mStates) {
            if (state.forming &&
                now >= state.forming->open_time + mInterval +
                           mCore->options.bar_close_grace) {
                Emit(state);
            }
        }
    }

    void Reset() override {
        std::lock_guard lock(mStateMutex);
        mStates.clear();
    }

    // Whether the bar opening at `open` is one to deliver once closed: newer
    // than the last delivered or, before any, closing after the stream began.
    bool Undelivered(const State& state, Timestamp open) const {
        return state.last_emitted ? open > *state.last_emitted
                                  : open + mInterval > mStartedAt;
    }

    // Requires mStateMutex: delivers the forming bar (queued for the stream
    // thread).
    void Emit(State& state) {
        const auto bar = *state.forming;
        state.forming.reset();
        state.last_emitted = bar.open_time;
        mLastEmitted[state.symbol] = bar.open_time;
        if (!mCore->KeepsBar(bar.open_time)) {
            return;  // after the regular session (see KeepsBar)
        }
        Deliver([this, symbol = state.symbol, bar] {
            mCallback(symbol, mTimeframe, bar);
        });
    }

    types::Timeframe mTimeframe;
    std::chrono::seconds mInterval;
    std::string mBarSize;
    BarCallback mCallback;
    Timestamp mStartedAt;
    std::mutex mStateMutex;
    std::map<std::int32_t, State> mStates;
    std::map<types::Symbol, Timestamp> mLastEmitted;
};

class QuoteStream final : public StreamBase {
   public:
    QuoteStream(std::shared_ptr<Core> core, std::vector<types::Symbol> symbols,
                QuoteCallback callback)
        : StreamBase(std::move(core), std::move(symbols)),
          mCallback(std::move(callback)) {
        Start();
    }

    ~QuoteStream() override { Stop(); }

   private:
    std::string_view Kind() const override { return "quotes"; }
    int CancelMessageId() const override {
        return ibkr::out::kCancelMarketData;
    }
    std::string CancelBody(std::int32_t id) const override {
        return ibkr::EncodeCancelMarketData(id);
    }

    Result<void> Subscribe(
        ibkr::Session& session,
        const std::vector<IbkrDataSource::ResolvedContract>& contracts,
        std::uint64_t generation, std::vector<std::int32_t>& sent) override {
        for (std::size_t i = 0; i < mSymbols.size(); ++i) {
            const auto& symbol = mSymbols[i];
            ibkr::MarketDataRequest request;
            request.req_id = session.NextRequestId();
            request.contract = Core::RequestContract(contracts[i]);
            {
                std::lock_guard lock(mQuoteMutex);
                types::Quote quote;
                quote.symbol = symbol;
                quote.venue = mCore->options.venue;
                // Each quote carries the whole book, so a side cleared here
                // is cleared where it is merged (Quote::MergeFrom).
                quote.full_book = true;
                mQuotes[request.req_id] = std::move(quote);
            }
            const auto id = request.req_id;
            session.Register(id, MakeHandlers(id, symbol, generation,
                                              [this, id](const ibkr::Message& m) {
                                                  OnMessage(id, m);
                                              }));
            sent.push_back(id);
            if (auto ok = session.Send(ibkr::out::kRequestMarketData,
                                       ibkr::EncodeMarketDataRequest(request));
                !ok) {
                return std::unexpected(ok.error());
            }
        }
        return {};
    }

    // The book from before the connection was lost is not the market's now,
    // and a kept request sends only what changes: a new bid would go out with
    // the old ask. So it is forgotten, and asked for again once IBKR is back;
    // ticks of the old request are ignored from then on.
    bool OnConnection(std::int32_t id, const ibkr::ErrorMessage& e) override {
        std::lock_guard lock(mQuoteMutex);
        mDelivered.erase(id);
        const auto it = mQuotes.find(id);
        if (it == mQuotes.end()) {
            return false;
        }
        if (e.code == 1102) {
            mQuotes.erase(it);
            return true;
        }
        types::Quote empty;
        empty.symbol = it->second.symbol;
        empty.venue = it->second.venue;
        empty.full_book = true;
        it->second = std::move(empty);
        return false;
    }

    void OnMessage(std::int32_t id, const ibkr::Message& m) {
        namespace tick = ibkr::tick;
        std::lock_guard lock(mQuoteMutex);
        auto it = mQuotes.find(id);
        if (it == mQuotes.end()) {
            return;
        }
        types::Quote& quote = it->second;
        bool changed = false;
        bool trade = false;  // the update carries a trade (last, size, time)
        auto size_of = [](const std::string& text) -> std::optional<Decimal> {
            if (text.empty()) {
                return std::nullopt;
            }
            auto size = Decimal::Parse(text);
            if (!size || size->IsNegative()) {
                return std::nullopt;
            }
            return size->Normalized();
        };
        if (m.id == ibkr::in::kTickPrice) {
            auto t = ibkr::DecodeTickPrice(m.payload);
            if (!t) {
                return;
            }
            if (t->price <= 0) {
                // -1: that side of the book is empty (a halt, the daily
                // break): drop the old price rather than keep it as current.
                switch (t->tick_type) {
                    case tick::kBid:
                    case tick::kDelayedBid:
                        changed = quote.bid.has_value();
                        quote.bid.reset();
                        quote.bid_size.reset();
                        break;
                    case tick::kAsk:
                    case tick::kDelayedAsk:
                        changed = quote.ask.has_value();
                        quote.ask.reset();
                        quote.ask_size.reset();
                        break;
                    default:
                        break;
                }
                if (changed) {
                    quote.received_time = mCore->options.clock();
                    DeliverQuote(id, quote, false);
                }
                return;
            }
            auto price = ibkr::FromDouble(t->price);
            if (!price) {
                return;
            }
            const auto size = size_of(t->size);
            switch (t->tick_type) {
                case tick::kBid:
                case tick::kDelayedBid:
                    quote.bid = *price;
                    if (size) {
                        quote.bid_size = size;
                    }
                    changed = true;
                    break;
                case tick::kAsk:
                case tick::kDelayedAsk:
                    quote.ask = *price;
                    if (size) {
                        quote.ask_size = size;
                    }
                    changed = true;
                    break;
                case tick::kLast:
                case tick::kDelayedLast:
                    quote.last = *price;
                    if (size) {
                        quote.last_size = size;
                    }
                    quote.last_taker_side.reset();
                    changed = true;
                    trade = true;
                    break;
                default:
                    break;
            }
        } else if (m.id == ibkr::in::kTickSize) {
            auto t = ibkr::DecodeTickSize(m.payload);
            if (!t) {
                return;
            }
            const auto size = size_of(t->size);
            if (!size) {
                return;
            }
            // A bid or ask size repeats the one its price tick carried, and
            // one for an empty side (the 0 after a -1 price) means nothing.
            switch (t->tick_type) {
                case tick::kBidSize:
                case tick::kDelayedBidSize:
                    if (quote.bid && quote.bid_size != size) {
                        quote.bid_size = size;
                        changed = true;
                    }
                    break;
                case tick::kAskSize:
                case tick::kDelayedAskSize:
                    if (quote.ask && quote.ask_size != size) {
                        quote.ask_size = size;
                        changed = true;
                    }
                    break;
                case tick::kLastSize:
                case tick::kDelayedLastSize:
                    quote.last_size = size;
                    changed = true;
                    trade = true;
                    break;
                default:
                    break;
            }
        } else if (m.id == ibkr::in::kTickString) {
            auto t = ibkr::DecodeTickString(m.payload);
            if (!t || (t->tick_type != tick::kLastTimestamp &&
                       t->tick_type != tick::kDelayedLastTimestamp)) {
                return;
            }
            std::int64_t seconds = 0;
            const auto& v = t->value;
            if (std::from_chars(v.data(), v.data() + v.size(), seconds).ec ==
                std::errc()) {
                quote.exchange_time = Timestamp(std::chrono::seconds(seconds));
                changed = true;
                trade = true;
            }
        }
        // A bid at or above the ask is, in trading, the moment between a
        // snapshot's bid and ask ticks: a book update that leaves it so waits
        // for the other side's tick. A trade is delivered all the same (an
        // auction can keep the book crossed for minutes), so none is missed,
        // with the book as last delivered rather than the crossed one.
        const bool crossed =
            quote.bid && quote.ask && *quote.bid >= *quote.ask;
        if (changed && (!crossed || trade)) {
            quote.received_time = mCore->options.clock();
            DeliverQuote(id, quote, crossed);
        }
    }

    // Requires mQuoteMutex: queues `quote` for the callback. With
    // `keep_book`, its bid and ask (crossed) are replaced by the last
    // delivered ones; otherwise they become the last delivered.
    void DeliverQuote(std::int32_t id, const types::Quote& quote,
                      bool keep_book) {
        types::Quote copy = quote;
        Book& book = mDelivered[id];
        if (keep_book) {
            copy.bid = book.bid;
            copy.bid_size = book.bid_size;
            copy.ask = book.ask;
            copy.ask_size = book.ask_size;
        } else {
            book = Book{quote.bid, quote.bid_size, quote.ask, quote.ask_size};
        }
        Deliver([this, copy = std::move(copy)] { mCallback(copy); });
    }

    void Reset() override {
        std::lock_guard lock(mQuoteMutex);
        mQuotes.clear();
        mDelivered.clear();
    }

    struct Book {
        std::optional<Decimal> bid;
        std::optional<Decimal> bid_size;
        std::optional<Decimal> ask;
        std::optional<Decimal> ask_size;
    };

    QuoteCallback mCallback;
    std::mutex mQuoteMutex;
    std::map<std::int32_t, types::Quote> mQuotes;
    std::map<std::int32_t, Book> mDelivered;  // the book as last delivered
};

Result<std::vector<types::Symbol>> NormalizeAll(
    const std::vector<std::string>& symbols) {
    std::vector<types::Symbol> out;
    for (const auto& s : symbols) {
        auto n = types::NormalizeSymbol(s);
        if (!n) {
            return std::unexpected(n.error());
        }
        auto parts = types::SplitSymbol(*n);
        if (!parts || parts->quote) {
            return MakeError(ErrorCategory::kUnsupported,
                             "IBKR symbols are roots such as NQ, not pairs: " +
                                 *n);
        }
        out.push_back(*n);
    }
    if (out.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "IBKR: no symbols to stream");
    }
    return out;
}

}  // namespace

// --- IbkrDataSource -----------------------------------------------------

IbkrDataSource::IbkrDataSource(Options options)
    : mCore(std::make_shared<Core>(std::move(options))) {}

IbkrDataSource::~IbkrDataSource() {
    // Subscriptions hold the core (and so the session) until they stop; with
    // none left, this closes the connection.
    if (mCore.use_count() == 1) {
        mCore->CloseSession();
    }
}

std::string_view IbkrDataSource::Name() const { return mCore->options.venue; }

std::shared_ptr<const types::MarketHours> IbkrDataSource::Hours() const {
    return mCore->hours;
}

Result<IbkrDataSource::ResolvedContract> IbkrDataSource::Resolve(
    const types::Symbol& symbol) {
    return mCore->Resolve(symbol);
}

Result<types::SymbolInfo> IbkrDataSource::GetSymbolInfo(
    const types::Symbol& symbol) {
    auto normalized = NormalizeAll({symbol});
    if (!normalized) {
        return std::unexpected(normalized.error());
    }
    auto resolved = mCore->Resolve(normalized->front());
    if (!resolved) {
        return std::unexpected(resolved.error());
    }
    return types::SymbolInfo{normalized->front(), resolved->tick_size,
                             Decimal::FromInt(1), Decimal::FromInt(1),
                             Decimal()};
}

namespace {

// Without a market data subscription IBKR serves historical bars only some
// 15 minutes late (notice 2188), so a bar stream would deliver nothing: every
// bar it saw would have closed before it started. Fetched bars are allowed.
// How far back delayed historical data can end: its newest bar, when it
// ended later than this, may be incomplete.
constexpr std::chrono::minutes kDelayedHistoryEdge{30};

Result<void> StreamedBarsNeedLiveData(const IbkrDataSource::Options& options) {
    if (options.market_data_type == ibkr::MarketDataType::kLive) {
        return {};
    }
    return MakeError(ErrorCategory::kUnsupported,
                     "IBKR: streamed bars need a live market data "
                     "subscription; with market_data = \"delayed\" bars "
                     "can only be fetched (about 15 minutes late)");
}

}  // namespace

Result<std::vector<types::Bar>> IbkrDataSource::GetBars(
    const types::Symbol& symbol, types::Timeframe timeframe, Timestamp start,
    Timestamp end) {
    using std::chrono::days;
    if (end < start) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "IBKR: bar range ends before it starts");
    }
    auto bar_size = ibkr::BarSize(timeframe);
    if (!bar_size) {
        return std::unexpected(bar_size.error());
    }
    auto normalized = NormalizeAll({symbol});
    if (!normalized) {
        return std::unexpected(normalized.error());
    }
    auto resolved = mCore->Resolve(normalized->front());
    if (!resolved) {
        return std::unexpected(resolved.error());
    }
    const auto interval = *types::FixedDuration(timeframe);
    // Days per request: about 5,000 bars at most.
    const auto chunk_days = std::clamp<std::int64_t>(
        (5'000 * interval) / std::chrono::seconds(days(1)), 1, 365);
    const auto now = mCore->options.clock();
    std::map<Timestamp, types::Bar> bars;
    // Whole seconds, as the request's end time is written.
    Timestamp cursor = std::chrono::floor<std::chrono::seconds>(std::min(end, now));
    constexpr int kMaxRequests = 1'000;
    constexpr int kMaxEmptyPages = 4;
    int empty_pages = 0;
    bool rate_limited = false;
    bool newest_page = true;  // the first page answered, nearest the present
    for (int i = 0; i < kMaxRequests && cursor > start; ++i) {
        const auto span = cursor - start;
        const auto span_days = std::clamp<std::int64_t>(
            std::chrono::ceil<days>(span).count(), 1, chunk_days);
        ibkr::HistoricalDataRequest request;
        request.contract = Core::RequestContract(*resolved);
        request.end_date_time = std::format(
            "{:%Y%m%d-%H:%M:%S}", std::chrono::floor<std::chrono::seconds>(
                                      cursor));
        request.bar_size = *bar_size;
        request.duration = std::to_string(span_days) + " D";
        request.use_rth = !mCore->options.extended_hours;
        auto session = mCore->EnsureSession();
        if (!session) {
            return std::unexpected(session.error());
        }
        mCore->PaceHistory();
        bool delayed = false;
        auto page = (*session)->RequestHistoricalData(
            request, mCore->options.request_timeout, &delayed);
        if (!page && page.error().category == ErrorCategory::kRateLimit &&
            !rate_limited) {
            // A pacing violation (another program on the gateway, or bar
            // streams starting): wait as IBKR asks, then try the page once
            // more.
            rate_limited = true;
            mCore->options.sleep(page.error().retry_after.value_or(
                std::chrono::milliseconds(15'000)));
            --i;
            continue;
        }
        if (!page) {
            if (page.error().category == ErrorCategory::kTimeout) {
                mCore->CheckAlive(*session);
            }
            return std::unexpected(page.error());
        }
        rate_limited = false;  // one wait per page
        std::vector<types::Bar> converted;
        converted.reserve(page->size());
        for (const auto& raw : *page) {
            auto bar = ibkr::ToBar(raw);
            if (!bar) {
                return std::unexpected(bar.error());
            }
            converted.push_back(*bar);
        }
        std::optional<Timestamp> earliest;
        std::optional<Timestamp> newest;
        for (const auto& bar : converted) {
            if (!earliest || bar.open_time < *earliest) {
                earliest = bar.open_time;
            }
            if (!newest || bar.open_time > *newest) {
                newest = bar.open_time;
            }
        }
        // Delayed data (no subscription, or market_data = "delayed") ends
        // some 10-15 minutes back, mid-bar: its newest bar, if it ended
        // recently, may be cut short. A later fetch has it whole.
        // Only the newest page reaches the edge: an older page's newest bar
        // is followed by the newer page's bars, so it is whole.
        std::optional<Timestamp> cut_short;
        if (newest_page &&
            (delayed ||
             mCore->options.market_data_type != ibkr::MarketDataType::kLive) &&
            newest && *newest + interval > now - kDelayedHistoryEdge) {
            cut_short = newest;
        }
        newest_page = false;
        for (const auto& bar : converted) {
            if (bar.open_time >= start && bar.open_time < end &&
                bar.open_time + interval <= now && bar.open_time != cut_short &&
                mCore->KeepsBar(bar.open_time)) {
                bars[bar.open_time] = bar;
            }
        }
        if (earliest && *earliest < cursor) {
            cursor = *earliest;
            empty_pages = 0;
            continue;
        }
        // Nothing older in this window: a closed market (a weekend and a
        // holiday can outlast a short window), or the start of the
        // contract's history. Step past it, and stop after several in a row.
        if (++empty_pages >= kMaxEmptyPages) {
            break;
        }
        cursor -= days(span_days);
    }
    std::vector<types::Bar> out;
    out.reserve(bars.size());
    for (auto& [t, bar] : bars) {
        out.push_back(bar);
    }
    return out;
}

std::string IbkrDataSource::Contract(const types::Symbol& symbol) const {
    auto normalized = types::NormalizeSymbol(symbol);
    if (!normalized) {
        return {};
    }
    std::lock_guard lock(mCore->contracts_mutex);
    auto it = mCore->contracts.find(*normalized);
    return it == mCore->contracts.end() ? std::string{}
                                        : it->second.contract.local_symbol;
}

Result<std::unique_ptr<Subscription>> IbkrDataSource::StreamBars(
    const std::vector<std::string>& symbols, types::Timeframe timeframe,
    BarCallback callback) {
    if (auto ok = StreamedBarsNeedLiveData(mCore->options); !ok) {
        return std::unexpected(ok.error());
    }
    auto bar_size = ibkr::BarSize(timeframe);
    if (!bar_size) {
        return std::unexpected(bar_size.error());
    }
    auto normalized = NormalizeAll(symbols);
    if (!normalized) {
        return std::unexpected(normalized.error());
    }
    return std::make_unique<BarStream>(mCore, std::move(*normalized),
                                       timeframe, std::move(*bar_size),
                                       std::move(callback));
}

Result<std::unique_ptr<Subscription>> IbkrDataSource::StreamQuotes(
    const std::vector<std::string>& symbols, QuoteCallback callback) {
    auto normalized = NormalizeAll(symbols);
    if (!normalized) {
        return std::unexpected(normalized.error());
    }
    return std::make_unique<QuoteStream>(mCore, std::move(*normalized),
                                         std::move(callback));
}

}  // namespace kestrel::data
