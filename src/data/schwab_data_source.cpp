#include "kestrel/data/schwab_data_source.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>

#include "kestrel/data/guarded_callback.hpp"
#include "kestrel/data/symbols.hpp"
#include "kestrel/util/json.hpp"

namespace kestrel::data {

using types::ErrorCategory;
using types::MakeError;

namespace {

using namespace std::chrono;

// How much one price-history request covers. Schwab answers whole days, and
// takes ten days of minute bars and decades of daily ones in one request.
constexpr days kMinuteWindow{10};
constexpr days kLongWindow{20 * 365};
// Each request reaches a day further either side, as Schwab's days are not
// UTC days; the bars are trimmed to the range afterwards.
constexpr days kPad{1};
// An intraday range whose first bar comes later than this after its start
// began before Schwab's history (no market closes this long).
constexpr days kHistoryGap{7};

// When a bar that opens at `open` closes.
types::Timestamp BarEnd(types::Timestamp open, types::Timeframe tf) {
    if (const auto length = types::FixedDuration(tf)) {
        return open + *length;
    }
    // Monthly: the first of the next month.
    const year_month_day day{floor<days>(open)};
    const auto next = day.year() / day.month() / 1d + months(1);
    return sys_days{next};
}

}  // namespace

types::Result<SchwabFrequency> SchwabFrequencyFor(types::Timeframe tf) {
    using types::Timeframe;
    switch (tf) {
        case Timeframe::kM1:
            return SchwabFrequency{"minute", 1};
        case Timeframe::kM5:
            return SchwabFrequency{"minute", 5};
        case Timeframe::kM10:
            return SchwabFrequency{"minute", 10};
        case Timeframe::kM15:
            return SchwabFrequency{"minute", 15};
        case Timeframe::kM30:
            return SchwabFrequency{"minute", 30};
        case Timeframe::kD1:
            return SchwabFrequency{"daily", 1};
        case Timeframe::kW1:
            return SchwabFrequency{"weekly", 1};
        case Timeframe::kMo1:
            return SchwabFrequency{"monthly", 1};
        default:
            return MakeError(ErrorCategory::kUnsupported,
                             "Schwab does not offer " +
                                 std::string(types::ToString(tf)) + " bars");
    }
}

SchwabCalendar::SchwabCalendar(std::shared_ptr<SchwabApi> api,
                               std::string base_url,
                               std::function<types::Timestamp()> clock)
    : mApi(std::move(api)),
      mBaseUrl(std::move(base_url)),
      mClock(std::move(clock)),
      mWorker([this] { Work(); }) {}

SchwabCalendar::~SchwabCalendar() {
    {
        std::lock_guard lock(mMutex);
        mStopping = true;
    }
    mWake.notify_all();
    mWorker.join();
}

year_month_day SchwabCalendar::DateAt(types::Timestamp t) const {
    return mRules.DateAt(t);
}

types::Result<std::optional<types::TradingDay>>
SchwabCalendar::ParseMarketHours(std::string_view body) {
    auto json = util::ParseJson(body);
    if (!json) {
        return std::unexpected(json.error());
    }
    // {"equity": {"EQ": {...}}}; the inner key is "equity" on a closed day.
    const auto equity = json->is_object() ? json->find("equity") : json->end();
    if (equity == json->end() || !equity->is_object() || equity->empty() ||
        !equity->begin()->is_object()) {
        return MakeError(ErrorCategory::kParse,
                         "schwab markets: no equity hours");
    }
    const auto& day = *equity->begin();
    const auto open = day.find("isOpen");
    if (open == day.end() || !open->is_boolean()) {
        return MakeError(ErrorCategory::kParse, "schwab markets: no isOpen");
    }
    if (!open->get<bool>()) {
        return std::optional<types::TradingDay>{};
    }
    // The first interval's start or the last one's end of a session; nullopt
    // if the session is absent, an error if it is there but malformed.
    const auto hours = day.find("sessionHours");
    const auto edge =
        [&](const char* session,
            bool start) -> types::Result<std::optional<types::Timestamp>> {
        if (hours == day.end() || !hours->is_object()) {
            return std::optional<types::Timestamp>{};
        }
        const auto list = hours->find(session);
        if (list == hours->end()) {
            return std::optional<types::Timestamp>{};
        }
        const char* field = start ? "start" : "end";
        if (!list->is_array() || list->empty()) {
            return MakeError(ErrorCategory::kParse,
                             std::string("schwab markets: bad ") + session);
        }
        const auto& interval = start ? list->front() : list->back();
        const auto text =
            interval.is_object() ? interval.find(field) : interval.end();
        if (text == interval.end() || !text->is_string()) {
            return MakeError(ErrorCategory::kParse,
                             std::string("schwab markets: ") + session +
                                 " without its " + field);
        }
        auto t = types::ParseIso8601(text->get<std::string>());
        if (!t) {
            return std::unexpected(t.error());
        }
        return std::optional(*t);
    };
    auto regular_open = edge("regularMarket", true);
    auto regular_close = edge("regularMarket", false);
    auto pre_open = edge("preMarket", true);
    auto post_close = edge("postMarket", false);
    for (const auto* r :
         {&regular_open, &regular_close, &pre_open, &post_close}) {
        if (!*r) {
            return std::unexpected(r->error());
        }
    }
    if (!*regular_open || !*regular_close) {
        return MakeError(ErrorCategory::kParse,
                         "schwab markets: an open day without regular hours");
    }
    return std::optional(types::TradingDay{
        pre_open->value_or(**regular_open), **regular_open, **regular_close,
        post_close->value_or(**regular_close)});
}

namespace {

std::string DateText(year_month_day date) {
    char text[16];
    std::snprintf(
        text, sizeof text, "%04d-%02u-%02u", static_cast<int>(date.year()),
        static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()));
    return text;
}

std::string Describe(const std::optional<types::TradingDay>& day) {
    return day ? types::FormatIso8601(day->open) + " to " +
                     types::FormatIso8601(day->close)
               : std::string("closed");
}

}  // namespace

types::Result<std::optional<types::TradingDay>> SchwabCalendar::Ask(
    year_month_day date) const {
    net::HttpRequest request;
    request.url = mBaseUrl + "/markets";
    request.query = {{"markets", "equity"}, {"date", DateText(date)}};
    auto response = mApi->Send(std::move(request));
    if (!response) {
        return std::unexpected(response.error());
    }
    auto parsed = ParseMarketHours(response->body);
    if (parsed && *parsed && mRules.DateAt((**parsed).open) != date) {
        return MakeError(ErrorCategory::kParse,
                         "schwab markets: the hours are for another date");
    }
    return parsed;
}

void SchwabCalendar::Work() {
    std::unique_lock lock(mMutex);
    const auto ready = [this] { return mStopping || !mQueue.empty(); };
    for (;;) {
        if (!mDeferred.empty() && mClock() >= mRetryAt) {
            // The wait after a failure is over: ask about the dates it held
            // back, which no caller may ask about again.
            for (const year_month_day& date : mDeferred) {
                if (!mDays.contains(date) && mQueued.insert(date).second) {
                    mQueue.push_back(date);
                }
            }
            mDeferred.clear();
        }
        if (mDeferred.empty()) {
            mWake.wait(lock, ready);
        } else {
            // mRetryAt is on mClock, which need not be the system clock:
            // look again every 30 s.
            mWake.wait_for(lock, std::chrono::seconds(30), ready);
        }
        if (mStopping) {
            return;
        }
        if (mQueue.empty()) {
            continue;
        }
        const year_month_day date = mQueue.front();
        mQueue.pop_front();
        if (mClock() < mRetryAt) {
            mQueued.erase(date);
            mDeferred.insert(date);  // asked once the wait is over
            mIdle.notify_all();
            continue;
        }
        lock.unlock();
        auto schwab = Ask(date);
        // What to log, once the lock is released.
        std::optional<std::pair<spdlog::level::level_enum, std::string>> note;
        if (!schwab) {
            note.emplace(spdlog::level::warn,
                         "schwab: cannot read the market hours for " +
                             DateText(date) + " (" + schwab.error().ToString() +
                             "); using the US equity rules, and asking again "
                             "in 10 minutes");
        }
        lock.lock();
        mQueued.erase(date);
        if (!schwab) {
            mRetryAt = mClock() + minutes(10);
        } else {
            // Only dates the rules open are asked about. Schwab can only
            // restrict them: each time from whichever is more restrictive.
            const auto rules = mRules.On(date);
            std::optional<types::TradingDay> chosen;
            if (*schwab && rules) {
                types::TradingDay day{
                    std::max((*schwab)->pre_open, rules->pre_open),
                    std::max((*schwab)->open, rules->open),
                    std::min((*schwab)->close, rules->close),
                    std::min((*schwab)->post_close, rules->post_close)};
                if (day.open < day.close) {
                    chosen = day;
                }
            }
            if (*schwab != rules) {
                note.emplace(chosen != rules ? spdlog::level::info
                                             : spdlog::level::debug,
                             "schwab: market hours for " + DateText(date) +
                                 " differ from the US equity rules (Schwab: " +
                                 Describe(*schwab) +
                                 "; rules: " + Describe(rules) + "); using " +
                                 Describe(chosen));
            }
            mDays.emplace(date, chosen);
        }
        if (mQueue.empty()) {
            mIdle.notify_all();
        }
        if (note) {
            lock.unlock();
            spdlog::log(note->first, "{}", note->second);
            lock.lock();
        }
    }
}

void SchwabCalendar::WaitForRequests() const {
    std::unique_lock lock(mMutex);
    mIdle.wait(lock, [this] { return mQueued.empty(); });
}

std::optional<types::TradingDay> SchwabCalendar::On(year_month_day date) const {
    // A day the rules close stays closed whatever Schwab says.
    auto rules = mRules.On(date);
    if (!rules) {
        return std::nullopt;
    }
    std::lock_guard lock(mMutex);
    if (const auto it = mDays.find(date); it != mDays.end()) {
        return it->second;
    }
    const auto now = mClock();
    const sys_days today{mRules.DateAt(now)};
    // Schwab accepts 7 days back and a year ahead; keep inside both.
    const bool in_window = sys_days{date} >= today - days(6) &&
                           sys_days{date} <= today + days(364);
    if (in_window && now >= mRetryAt && mQueued.insert(date).second) {
        mQueue.push_back(date);
        mWake.notify_one();
    }
    return rules;  // until Schwab's answer is in
}

SchwabDataSource::SchwabDataSource(std::shared_ptr<SchwabApi> api,
                                   Options options)
    : mApi(std::move(api)),
      mOptions(std::move(options)),
      mStreamer(std::make_shared<SchwabStreamer>(
          mApi, mOptions.trader_url, mOptions.make_socket,
          mOptions.takeover_reconnect, mOptions.clock)) {
    auto calendar = std::make_shared<const SchwabCalendar>(
        mApi, mOptions.base_url, mOptions.clock);
    mHours = std::make_shared<const types::MarketHours>(
        calendar, mOptions.extended_hours);
    mRegular = std::make_shared<const types::MarketHours>(calendar, false);
}

namespace {

// Schwab rejects a /pricehistory startDate before a symbol's listing (or
// before 1970) with HTTP 400 ("StartDate must be miliseconds from epoch").
// Both words must appear, so another 400 that names startDate still fails.
bool IsStartDateError(const types::Error& error) {
    if (error.http_status != 400) {
        return false;
    }
    const auto contains = [&](std::string_view needle) {
        return !std::ranges::search(error.message, needle,
                                    [](unsigned char a, unsigned char b) {
                                        return std::tolower(a) == b;
                                    })
                    .empty();
    };
    return contains("startdate") && contains("epoch");
}

// GetBars, apart from the data source, for the daily bar poller, which may
// run on after a call returns.
types::Result<std::vector<types::Bar>> FetchBars(
    SchwabApi& api, const SchwabDataSource::Options& options,
    const types::Symbol& symbol, types::Timeframe tf, types::Timestamp start,
    types::Timestamp end) {
    auto frequency = SchwabFrequencyFor(tf);
    if (!frequency) {
        return std::unexpected(frequency.error());
    }
    auto native = ToSchwabSymbol(symbol);
    if (!native) {
        return std::unexpected(native.error());
    }
    if (end < start) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "GetBars: end precedes start");
    }
    constexpr types::Timestamp kEpoch{};
    if (end <= kEpoch) {
        return std::vector<types::Bar>{};
    }
    const bool intraday = frequency->frequency_type == "minute";
    const auto window = intraday ? kMinuteWindow : kLongWindow;
    const types::Timestamp now = options.clock();
    const types::Timestamp clamped_start = std::max(start, kEpoch);

    const auto send_range = [&](types::Timestamp req_start,
                                types::Timestamp req_end) {
        net::HttpRequest request;
        request.url = options.base_url + "/pricehistory";
        request.query = {
            {"symbol", *native},
            // Minute bars come only with periodType=day; daily, weekly and
            // monthly all come with year.
            {"periodType", intraday ? "day" : "year"},
            {"frequencyType", std::string(frequency->frequency_type)},
            {"frequency", std::to_string(frequency->frequency)},
            {"startDate", std::to_string(types::ToEpochMillis(req_start))},
            {"endDate", std::to_string(types::ToEpochMillis(req_end))}};
        if (intraday) {
            // Schwab's default is true.
            request.query["needExtendedHoursData"] =
                options.extended_hours ? "true" : "false";
        }
        return util::Retry(
            options.retry, [&] { return api.Send(request); }, options.sleeper);
    };
    const auto wrap_error = [&](types::Error error) {
        error.message = "schwab pricehistory " + *native + ": " + error.message;
        return std::unexpected(std::move(error));
    };

    types::Timestamp min_start = kEpoch;
    bool any_accepted = false;  // a request answered, candles or none
    std::vector<types::Bar> bars;
    for (types::Timestamp since = clamped_start; since < end;) {
        const types::Timestamp until = std::min<types::Timestamp>(
            end, since + duration_cast<milliseconds>(window));
        // Daily and longer candles are stamped midnight US Central (05:00 or
        // 06:00 UTC) and floored to 00:00 UTC, so an `until` early in a UTC day
        // (e.g. 01:00Z) still covers that day's candle and must probe to 23:59.
        const types::Timestamp high =
            intraday ? until - milliseconds(1)
                     : floor<days>(until - milliseconds(1)) + days(1) -
                           milliseconds(1);
        if (high < min_start) {
            since = until;
            continue;
        }
        const types::Timestamp req_start = std::max(min_start, since - kPad);
        const types::Timestamp req_end = until + kPad;
        auto response = send_range(req_start, req_end);
        if (!response) {
            if (!IsStartDateError(response.error())) {
                return wrap_error(std::move(response.error()));
            }
            if (high <= req_start) {
                min_start = std::max(min_start, high + milliseconds(1));
                since = until;
                continue;
            }
            auto probe = send_range(high, req_end);
            if (!probe) {
                if (IsStartDateError(probe.error())) {
                    min_start = std::max(min_start, high + milliseconds(1));
                    since = until;
                    continue;
                }
                return wrap_error(std::move(probe.error()));
            }
            types::Timestamp bad_ts = req_start;
            types::Timestamp good_ts = high;
            net::HttpResponse best = std::move(*probe);
            // Coarse-to-fine search (days -> hours -> minutes -> ms) finds the
            // listing day in O(log days) requests while keeping `best` from the
            // earliest accepted startDate.
            for (const milliseconds step :
                 {duration_cast<milliseconds>(days(1)),
                  duration_cast<milliseconds>(hours(1)),
                  duration_cast<milliseconds>(minutes(1)), milliseconds(1)}) {
                const types::Timestamp first(
                    ((bad_ts.time_since_epoch() / step) + 1) * step);
                const types::Timestamp last(
                    ((good_ts.time_since_epoch() - milliseconds(1)) / step) *
                    step);
                if (first <= last) {
                    std::int64_t lo = -1;
                    std::int64_t hi = (last - first) / step + 1;
                    while (hi - lo > 1) {
                        const std::int64_t mid = lo + (hi - lo) / 2;
                        const types::Timestamp candidate = first + mid * step;
                        auto res = send_range(candidate, req_end);
                        if (res) {
                            hi = mid;
                            good_ts = candidate;
                            best = std::move(*res);
                        } else if (IsStartDateError(res.error())) {
                            lo = mid;
                            bad_ts = candidate;
                        } else {
                            return wrap_error(std::move(res.error()));
                        }
                    }
                }
                if (good_ts - bad_ts <= milliseconds(1)) {
                    break;
                }
                // When `good_ts` lands on a `step` boundary, probe 1 ms earlier
                // to stop at once if exact (e.g. 00:00Z) or descend into the
                // prior step for intra-step cutoffs (e.g. 05:00Z or 13:30Z).
                if (good_ts.time_since_epoch() % step == milliseconds(0)) {
                    const types::Timestamp check = good_ts - milliseconds(1);
                    auto res = send_range(check, req_end);
                    if (res) {
                        good_ts = check;
                        best = std::move(*res);
                    } else if (IsStartDateError(res.error())) {
                        bad_ts = check;
                        break;
                    } else {
                        return wrap_error(std::move(res.error()));
                    }
                }
            }
            min_start = std::max(min_start, good_ts);
            response = std::move(best);
        }
        any_accepted = true;
        auto json = util::ParseJson(response->body);
        if (!json) {
            return std::unexpected(json.error());
        }
        const auto candles = json->find("candles");
        if (!json->is_object() || candles == json->end() ||
            !candles->is_array()) {
            return MakeError(ErrorCategory::kParse,
                             "schwab pricehistory: no candles array");
        }
        for (const auto& candle : *candles) {
            const auto datetime = candle.find("datetime");
            if (!candle.is_object() || datetime == candle.end() ||
                !datetime->is_number_integer()) {
                return MakeError(ErrorCategory::kParse,
                                 "schwab pricehistory: malformed candle");
            }
            types::Bar bar;
            bar.open_time =
                types::FromEpochMillis(datetime->get<std::int64_t>());
            if (!intraday) {
                bar.open_time = floor<days>(bar.open_time);
            }
            for (auto [field, out] : {std::pair{"open", &bar.open},
                                      {"high", &bar.high},
                                      {"low", &bar.low},
                                      {"close", &bar.close},
                                      {"volume", &bar.volume}}) {
                const auto value = candle.find(field);
                if (value == candle.end()) {
                    return MakeError(ErrorCategory::kParse,
                                     std::string("schwab pricehistory: "
                                                 "candle without ") +
                                         field);
                }
                auto decimal = util::JsonDecimal(*value);
                if (!decimal) {
                    return std::unexpected(decimal.error());
                }
                *out = *decimal;
            }
            if (bar.open_time >= clamped_start && bar.open_time < end &&
                BarEnd(bar.open_time, tf) <= now) {
                bars.push_back(bar);
            }
        }
        since = until;
    }
    // The padded requests overlap.
    std::ranges::sort(bars, {}, &types::Bar::open_time);
    const auto dupes = std::ranges::unique(bars, {}, &types::Bar::open_time);
    bars.erase(dupes.begin(), dupes.end());

    const types::Timestamp effective_start = std::max(clamped_start, min_start);
    if (min_start > clamped_start) {
        // Schwab refused a start as before the listing. Say so: should it
        // refuse every start (a changed API, say), the empty answer would
        // otherwise pass for a symbol listed after `end`. An accepted start
        // with no candles (a weekend, or before the intraday history) is
        // not that.
        if (!any_accepted) {
            spdlog::warn(
                "schwab: {} {} refused every start from {} to {} as before "
                "the listing; no bars",
                *native, types::ToString(tf), types::FormatIso8601(start),
                types::FormatIso8601(end));
        } else {
            spdlog::info(
                "schwab: {} {} refused starts before {} as before the "
                "listing ({} asked for)",
                *native, types::ToString(tf), types::FormatIso8601(min_start),
                types::FormatIso8601(start));
        }
    }
    if (intraday && effective_start + kHistoryGap < std::min(end, now) &&
        (bars.empty() ||
         bars.front().open_time > effective_start + kHistoryGap)) {
        spdlog::warn(
            "schwab: {} {} bars start {} although {} was asked for; Schwab "
            "keeps a limited intraday history (about 48 days of 1-minute "
            "bars)",
            *native, types::ToString(tf),
            bars.empty() ? std::string("nowhere")
                         : types::FormatIso8601(bars.front().open_time),
            types::FormatIso8601(start));
    }
    return bars;
}

// StreamBars for daily bars. Schwab streams minutes only, and a day built
// from them would miss the opening and closing auctions (and, after a start
// in the session, the minutes before it), so each day's own candle, the bar
// GetBars and the backtests use, is fetched once that day (00:00 to 00:00 UTC,
// as Kestrel's daily bars run) has ended: `delay` after 00:00 UTC, then every
// `retry` until every symbol's bar has come, for at most `patience`. A day
// without a regular session has no bar and is not asked about. A day still
// missing is asked for again with the next one.
class DailyBarPoller final : public Subscription {
   public:
    using Fetch = std::function<types::Result<std::vector<types::Bar>>(
        const types::Symbol&, types::Timestamp, types::Timestamp)>;
    using Park = std::function<void(types::Timestamp, std::function<void()>)>;
    struct Timing {
        milliseconds delay;
        milliseconds retry;
        milliseconds patience;
        std::function<types::Timestamp()> clock;
        Park park;
    };

    DailyBarPoller(std::vector<types::Symbol> symbols, Fetch fetch,
                   BarCallback callback,
                   std::shared_ptr<const types::MarketHours> regular,
                   Timing timing)
        : mFetch(std::move(fetch)),
          mCallback(std::move(callback)),
          mRegular(std::move(regular)),
          mTiming(std::move(timing)) {
        // Bars that closed before the subscription are the warmup's: the
        // stream starts with today's.
        const types::Timestamp yesterday =
            floor<days>(mTiming.clock()) - days(1);
        for (auto& symbol : symbols) {
            mLast.emplace(std::move(symbol), yesterday);
        }
        mWorker = std::thread([this] { Work(); });
    }
    ~DailyBarPoller() override { Stop(); }

    void Stop() override {
        {
            std::lock_guard lock(mGate->mutex);
            mGate->stopping = true;
        }
        mGate->wake.notify_all();
        if (mWorker.joinable() &&
            mWorker.get_id() != std::this_thread::get_id()) {
            mWorker.join();
        }
    }

   private:
    struct Gate {
        std::mutex mutex;  // leaf lock: guards stopping and wakes
        std::condition_variable wake;
        std::uint64_t wakes = 0;
        bool stopping = false;
    };

    // Waits until the clock reaches `until`; false once stopped.
    bool SleepUntil(types::Timestamp until) {
        std::unique_lock lock(mGate->mutex);
        if (!mTiming.park) {
            while (!mGate->stopping) {
                const types::Timestamp now = mTiming.clock();
                if (now >= until) {
                    return true;
                }
                mGate->wake.wait_for(lock, until - now);
            }
            return false;
        }
        if (mGate->stopping) {
            return false;
        }
        lock.unlock();
        if (mTiming.clock() >= until) {
            return true;
        }
        mTiming.park(until, [weak = std::weak_ptr<Gate>(mGate)] {
            if (auto gate = weak.lock()) {
                {
                    std::lock_guard wake_lock(gate->mutex);
                    ++gate->wakes;
                }
                gate->wake.notify_all();
            }
        });
        lock.lock();
        for (;;) {
            if (mGate->stopping) {
                return false;
            }
            const std::uint64_t seen = mGate->wakes;
            lock.unlock();
            if (mTiming.clock() >= until) {
                return true;
            }
            lock.lock();
            mGate->wake.wait(
                lock, [&] { return mGate->stopping || mGate->wakes != seen; });
        }
    }

    void Work() {
        for (;;) {
            const types::Timestamp day_end =
                floor<days>(mTiming.clock()) + days(1);
            if (!SleepUntil(day_end + mTiming.delay)) {
                return;
            }
            const types::Timestamp day = day_end - days(1);
            if (!mRegular->AnyOpen(day, day_end)) {
                continue;
            }
            const types::Timestamp give_up = day_end + mTiming.patience;
            while (!FetchUpTo(day)) {
                const types::Timestamp next = mTiming.clock() + mTiming.retry;
                if (next > give_up) {
                    spdlog::warn(
                        "schwab: no daily bar yet for the day {}; asking again "
                        "after the next day",
                        types::FormatIso8601(day));
                    break;
                }
                if (!SleepUntil(next)) {
                    return;
                }
            }
        }
    }

    // Gives each symbol's bars after the last one given, up to `day`'s;
    // true once every symbol has had `day`'s.
    bool FetchUpTo(types::Timestamp day) {
        bool all = true;
        for (auto& [symbol, last] : mLast) {
            if (last >= day) {
                continue;
            }
            auto bars = mFetch(symbol, last + days(1), day + days(1));
            if (!bars) {
                spdlog::warn("schwab: daily bars for {}: {}", symbol,
                             bars.error().ToString());
                all = false;
                continue;
            }
            for (const types::Bar& bar : *bars) {
                if (bar.open_time > last) {
                    CallGuarded("schwab: daily bar callback", mCallback, symbol,
                                types::Timeframe::kD1, bar);
                    last = bar.open_time;
                }
            }
            all = all && last >= day;
        }
        return all;
    }

    Fetch mFetch;
    BarCallback mCallback;
    std::shared_ptr<const types::MarketHours> mRegular;
    Timing mTiming;
    std::map<types::Symbol, types::Timestamp> mLast;  // the worker's alone
    std::shared_ptr<Gate> mGate = std::make_shared<Gate>();
    std::thread mWorker;  // last: starts once the rest is built
};

}  // namespace

types::Result<std::vector<types::Bar>> SchwabDataSource::GetBars(
    const types::Symbol& symbol, types::Timeframe tf, types::Timestamp start,
    types::Timestamp end) {
    return FetchBars(*mApi, mOptions, symbol, tf, start, end);
}

types::Result<std::unique_ptr<Subscription>> SchwabDataSource::StreamQuotes(
    const std::vector<std::string>& symbols, QuoteCallback callback) {
    if (symbols.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "StreamQuotes: no symbols");
    }
    if (!callback) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "StreamQuotes: no callback");
    }
    auto keys = Keys(symbols);
    if (!keys) {
        return std::unexpected(keys.error());
    }
    return mStreamer->SubscribeQuotes(*keys, std::move(callback));
}

types::Result<std::unique_ptr<Subscription>> SchwabDataSource::StreamBars(
    const std::vector<std::string>& symbols, types::Timeframe timeframe,
    BarCallback callback) {
    using types::Timeframe;
    if (symbols.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "StreamBars: no symbols");
    }
    if (!callback) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "StreamBars: no callback");
    }
    if (timeframe == Timeframe::kD1) {
        std::vector<types::Symbol> normalized;
        for (const auto& symbol : symbols) {
            auto one = types::NormalizeSymbol(symbol);
            if (!one) {
                return std::unexpected(one.error());
            }
            if (auto native = ToSchwabSymbol(*one); !native) {
                return std::unexpected(native.error());
            }
            normalized.push_back(std::move(*one));
        }
        return std::make_unique<DailyBarPoller>(
            std::move(normalized),
            [api = mApi, options = mOptions](const types::Symbol& symbol,
                                             types::Timestamp start,
                                             types::Timestamp end) {
                return FetchBars(*api, options, symbol, Timeframe::kD1, start,
                                 end);
            },
            std::move(callback), mRegular,
            DailyBarPoller::Timing{
                mOptions.daily_bar_delay, mOptions.daily_bar_retry,
                mOptions.daily_bar_patience, mOptions.clock,
                mOptions.daily_bar_park});
    }
    if (timeframe != Timeframe::kM1 && timeframe != Timeframe::kM5 &&
        timeframe != Timeframe::kM10 && timeframe != Timeframe::kM15 &&
        timeframe != Timeframe::kM30) {
        return MakeError(ErrorCategory::kUnsupported,
                         "Schwab streams 1m, 5m, 10m, 15m, 30m and 1d bars, "
                         "not " +
                             std::string(types::ToString(timeframe)));
    }
    auto keys = Keys(symbols);
    if (!keys) {
        return std::unexpected(keys.error());
    }
    if (!mOptions.extended_hours) {
        try {
            // Loads the time zone, without asking Schwab anything.
            (void)types::UsEquityCalendar().DateAt(types::Now());
        } catch (const std::exception& e) {
            return MakeError(ErrorCategory::kUnsupported,
                             "StreamBars needs New York time for the regular "
                             "session, and the time zone database is "
                             "missing (install tzdata): " +
                                 std::string(e.what()));
        }
        callback = [inner = std::move(callback), regular = mRegular](
                       const types::Symbol& symbol, Timeframe tf,
                       const types::Bar& bar) {
            // The session's edges (09:30, 13:00, 16:00) are on every
            // timeframe's boundaries, so a bar is all in it or all out of it.
            if (regular->IsOpen(bar.open_time)) {
                inner(symbol, tf, bar);
            }
        };
    }
    return mStreamer->SubscribeBars(*keys, timeframe, std::move(callback));
}

types::Result<std::vector<std::string>> SchwabDataSource::Keys(
    const std::vector<std::string>& symbols) const {
    std::vector<std::string> keys;
    for (const auto& symbol : symbols) {
        auto normalized = types::NormalizeSymbol(symbol);
        if (!normalized) {
            return std::unexpected(normalized.error());
        }
        auto native = ToSchwabSymbol(*normalized);
        if (!native) {
            return std::unexpected(native.error());
        }
        keys.push_back(std::move(*native));
    }
    return keys;
}

types::Result<types::SymbolInfo> SchwabDataSource::GetSymbolInfo(
    const types::Symbol& symbol) {
    auto normalized = types::NormalizeSymbol(symbol);
    if (!normalized) {
        return std::unexpected(normalized.error());
    }
    auto native = ToSchwabSymbol(*normalized);
    if (!native) {
        return std::unexpected(native.error());
    }
    {
        std::lock_guard lock(mSymbolMutex);
        if (const auto it = mSymbols.find(*normalized); it != mSymbols.end()) {
            return it->second;
        }
    }
    // A quote says whether Schwab knows the symbol, what it is, and its
    // price, which sets the tick.
    net::HttpRequest request;
    request.url = mOptions.base_url + "/quotes";
    request.query = {{"symbols", *native}, {"fields", "quote"}};
    auto response = util::Retry(
        mOptions.retry, [&] { return mApi->Send(request); }, mOptions.sleeper);
    if (!response) {
        auto error = response.error();
        error.message = "schwab quotes " + *native + ": " + error.message;
        return std::unexpected(std::move(error));
    }
    auto json = util::ParseJson(response->body);
    if (!json || !json->is_object()) {
        return MakeError(ErrorCategory::kParse, "schwab quotes: not an object");
    }
    const auto entry = json->find(*native);
    if (entry == json->end() || !entry->is_object()) {
        // Unknown symbols come back as {"errors":{"invalidSymbols":[...]}}.
        return MakeError(ErrorCategory::kNotFound,
                         "Schwab does not know the symbol " + *normalized);
    }
    const auto type_it = entry->find("assetMainType");
    const std::string type = type_it != entry->end() && type_it->is_string()
                                 ? type_it->get<std::string>()
                                 : std::string();
    if (type != "EQUITY") {
        return MakeError(
            ErrorCategory::kUnsupported,
            *normalized + " is " +
                (type.empty() ? std::string("of unknown type") : "a " + type) +
                " at Schwab; only stocks and ETFs are supported");
    }
    // The last price, or the bid or ask if nothing has traded.
    std::optional<types::Decimal> price;
    if (const auto quote = entry->find("quote");
        quote != entry->end() && quote->is_object()) {
        for (const char* field : {"lastPrice", "bidPrice", "askPrice"}) {
            const auto it = quote->find(field);
            if (it == quote->end()) {
                continue;
            }
            if (auto d = util::JsonDecimal(*it); d && d->Sign() > 0) {
                price = *d;
                break;
            }
        }
    }
    // US stocks quote in cents from $1, in hundredths of a cent below it.
    const bool sub_dollar = price && *price < types::Decimal::FromInt(1);
    types::SymbolInfo info{
        *normalized, sub_dollar ? types::Decimal(1, 4) : types::Decimal(1, 2),
        types::Decimal::FromInt(1), types::Decimal::FromInt(1),
        types::Decimal()};
    std::lock_guard lock(mSymbolMutex);
    mSymbols.emplace(*normalized, info);
    return info;
}

}  // namespace kestrel::data
