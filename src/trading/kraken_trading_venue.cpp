#include "kestrel/trading/kraken_trading_venue.hpp"

#include <ixwebsocket/IXWebSocket.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <random>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "kestrel/data/guarded_callback.hpp"
#include "kestrel/data/kraken_data_source.hpp"
#include "kestrel/data/symbols.hpp"
#include "kestrel/net/timed_http_client.hpp"
#include "kestrel/trading/client_order_id.hpp"
#include "kestrel/trading/order_recovery.hpp"
#include "kestrel/trading/order_rules.hpp"
#include "kestrel/util/hmac.hpp"
#include "kestrel/util/json.hpp"
#include "kestrel/util/url.hpp"

namespace kestrel::trading {

using nlohmann::json;
using types::ErrorCategory;
using types::MakeError;
using types::Result;

namespace {

constexpr auto kLookupPause = std::chrono::seconds(1);
// Rounds of lookups by client ID after an unknown outcome.
constexpr int kLookups = 2;
constexpr auto kClosedLookupSlack = std::chrono::minutes(5);
constexpr std::size_t kClosedOrdersPageSize = 50;
constexpr std::size_t kMaxClosedOrdersPages = 20;
constexpr std::size_t kMaxCancelBatchSize = 50;
constexpr std::size_t kMaxClientOrderIdLen = 18;
// Asked for as `limit` alongside `with_cursor=true` (Kraken's maximum is 100).
constexpr std::size_t kTradesPageSize = 100;
constexpr std::size_t kRememberedOrders = 10'000;

bool IsUnknownOrderError(const types::Error& error) {
    return error.category == ErrorCategory::kNotFound ||
           (error.provider_code &&
            error.provider_code->starts_with("EOrder:Invalid order"));
}

std::string AtScaleOf(const types::Decimal& value,
                      const types::Decimal& increment) {
    return value
        .Rescale(increment.Normalized().Scale(), types::Rounding::kNearest)
        .ToString();
}

std::string RandomTag() {
    static constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::random_device device;
    std::uniform_int_distribution<int> pick(0, sizeof kAlphabet - 2);
    std::string tag;
    for (int i = 0; i < 5; ++i) {
        tag += kAlphabet[pick(device)];
    }
    return tag;
}

bool IsHex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

bool IsUuid(std::string_view s) {
    if (s.size() == 32) {
        return std::ranges::all_of(s, IsHex);
    }
    if (s.size() != 36) {
        return false;
    }
    for (std::size_t i = 0; i < s.size(); ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? s[i] != '-' : !IsHex(s[i])) {
            return false;
        }
    }
    return true;
}

// Kraken accepts cl_ord_id as a long UUID (36 chars), a short UUID (32 hex
// chars), or free-form ASCII text up to 18 characters.
bool ValidClientOrderId(const std::string& id) {
    if (id.empty()) {
        return false;
    }
    if (IsUuid(id)) {
        return true;
    }
    if (id.size() > 18) {
        return false;
    }
    return std::ranges::all_of(id, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

// QueryOrders accepts a comma-delimited list of txids; reject empty or
// multi-ID strings so GetOrder and CancelOrder address a single order.
bool ValidOrderId(std::string_view id) {
    if (id.empty()) {
        return false;
    }
    return std::ranges::all_of(
        id, [](unsigned char c) { return c > ' ' && c < 0x7f && c != ','; });
}

std::string FormEncode(const KrakenTradingVenue::Params& params) {
    std::string out;
    for (const auto& [key, value] : params) {
        if (!out.empty()) {
            out += '&';
        }
        out += util::UrlEncode(key) + '=' + util::UrlEncode(value);
    }
    return out;
}

types::Error Malformed(const std::string& what) {
    return MakeError(ErrorCategory::kParse, "kraken: " + what).error();
}

Result<json> Member(const json& object, const char* key) {
    if (!object.is_object() || !object.contains(key)) {
        return std::unexpected(
            Malformed(std::string("missing \"") + key + '"'));
    }
    return object[key];
}

Result<types::Decimal> DecimalMember(const json& object, const char* key) {
    auto value = Member(object, key);
    if (!value) {
        return std::unexpected(value.error());
    }
    auto number = util::JsonDecimal(*value);
    if (!number) {
        return std::unexpected(Malformed(std::string("bad number in \"") + key +
                                         "\": " + number.error().message));
    }
    return *number;
}

Result<types::Decimal> OptionalDecimal(const json& object, const char* key) {
    if (!object.is_object()) {
        return std::unexpected(Malformed("expected an object"));
    }
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) {
        return types::Decimal();
    }
    auto number = util::JsonDecimal(*it);
    if (!number) {
        return std::unexpected(Malformed(std::string("bad number in \"") + key +
                                         "\": " + number.error().message));
    }
    return *number;
}

// A number that may be missing or null (empty then).
Result<std::optional<types::Decimal>> NullableDecimal(const json& object,
                                                      const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) {
        return std::optional<types::Decimal>{};
    }
    auto number = util::JsonDecimal(*it);
    if (!number) {
        return std::unexpected(Malformed(std::string("bad number in \"") + key +
                                         "\": " + number.error().message));
    }
    return std::optional<types::Decimal>{*number};
}

Result<std::string> TextMember(const json& object, const char* key) {
    auto value = Member(object, key);
    if (!value) {
        return std::unexpected(value.error());
    }
    if (!value->is_string()) {
        return std::unexpected(
            Malformed(std::string("\"") + key + "\" is not a string"));
    }
    return value->get<std::string>();
}

std::string OptionalText(const json& object, const char* key) {
    if (object.is_object() && object.contains(key) && object[key].is_string()) {
        return object[key].get<std::string>();
    }
    return {};
}

// Kraken timestamps are floating-point epoch seconds (which util::ParseJson
// preserves as exact decimal strings, or integers when whole).
Result<types::Timestamp> TimestampFromSeconds(const json& value,
                                              const char* key) {
    auto seconds = util::JsonDecimal(value);
    if (!seconds || seconds->IsNegative()) {
        return std::unexpected(
            Malformed(std::string("bad timestamp in \"") + key + '"'));
    }
    const std::int64_t ms = (*seconds * types::Decimal::FromInt(1000))
                                .Rescale(0, types::Rounding::kNearest)
                                .Mantissa();
    return types::FromEpochMillis(ms);
}

// Kraken sorts ClosedOrders newest-first by `closetm` (`closetime` fallback).
// An old resting order cancelled just now has an old `opentm` and a recent
// `closetm`, so window coverage checks `closetm` (with `opentm` as fallback).
Result<types::Timestamp> ClosedEntryTime(const json& order) {
    types::Timestamp best{};
    for (const char* close_key : {"closetm", "closetime"}) {
        if (order.contains(close_key) && !order[close_key].is_null()) {
            auto closed = TimestampFromSeconds(order[close_key], close_key);
            if (!closed) {
                return std::unexpected(closed.error());
            }
            if (closed->time_since_epoch().count() > 0) {
                best = *closed;
                break;
            }
        }
    }
    if (order.contains("opentm") && !order["opentm"].is_null()) {
        auto opened = TimestampFromSeconds(order["opentm"], "opentm");
        if (!opened) {
            return std::unexpected(opened.error());
        }
        if (*opened > best) {
            best = *opened;
        }
    }
    return best;
}

Result<types::Side> SideFrom(const std::string& side) {
    if (side == "buy") {
        return types::Side::kBuy;
    }
    if (side == "sell") {
        return types::Side::kSell;
    }
    return std::unexpected(Malformed("unknown order side \"" + side + "\""));
}

// Kestrel places only `market`, `limit` and `stop-loss`; the remaining Kraken
// types (`iceberg`, `settle-position`, `take-profit*`, `trailing-stop*`) map
// here so external orders on the account do not fail `GetOpenOrders` /
// `GetOrder` with `kParse`.
Result<types::OrderType> OrderTypeFrom(const std::string& type) {
    if (type == "market") {
        return types::OrderType::kMarket;
    }
    if (type == "limit" || type == "iceberg" || type == "settle-position") {
        return types::OrderType::kLimit;
    }
    if (type == "stop-loss" || type == "stop-loss-limit" ||
        type == "take-profit" || type == "take-profit-limit" ||
        type == "trailing-stop" || type == "trailing-stop-limit") {
        return types::OrderType::kStop;
    }
    return std::unexpected(Malformed("unknown order type \"" + type + "\""));
}

Result<types::TimeInForce> TimeInForceFrom(const std::string& tif) {
    std::string upper = tif;
    for (char& c : upper) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    if (upper.empty() || upper == "GTC" || upper == "GTD") {
        return types::TimeInForce::kGtc;
    }
    if (upper == "IOC") {
        return types::TimeInForce::kIoc;
    }
    if (upper == "FOK") {
        return types::TimeInForce::kFok;
    }
    return std::unexpected(Malformed("unknown time in force \"" + tif + "\""));
}

Result<types::OrderState> OrderStateFrom(const std::string& status,
                                         const types::Decimal& filled) {
    if (status == "closed") {
        return !filled.IsZero() ? types::OrderState::kFilled
                                : types::OrderState::kExpired;
    }
    if (status == "canceled" || status == "cancelled") {
        return types::OrderState::kCancelled;
    }
    if (status == "expired") {
        return types::OrderState::kExpired;
    }
    if (status == "open" || status == "pending") {
        return !filled.IsZero() ? types::OrderState::kPartiallyFilled
                                : types::OrderState::kNew;
    }
    return std::unexpected(
        Malformed("unknown order status \"" + status + "\""));
}

Result<std::string> DecodeSecret(std::string_view base64_secret) {
    if (base64_secret.empty()) {
        return MakeError(ErrorCategory::kAuth, "kraken: empty API secret");
    }
    auto decoded = util::Base64Decode(base64_secret);
    if (!decoded || decoded->empty()) {
        return MakeError(ErrorCategory::kAuth,
                         "kraken: invalid API secret (expected base64)");
    }
    return decoded;
}

std::string SignWithDecodedSecret(std::string_view uri_path,
                                  std::string_view nonce,
                                  std::string_view post_data,
                                  std::string_view decoded_secret) {
    std::string nonce_and_body;
    nonce_and_body.reserve(nonce.size() + post_data.size());
    nonce_and_body.append(nonce);
    nonce_and_body.append(post_data);
    const std::string sha = util::Sha256(nonce_and_body);
    std::string message;
    message.reserve(uri_path.size() + sha.size());
    message.append(uri_path);
    message.append(sha);
    return util::Base64Encode(util::HmacSha512(decoded_secret, message));
}

// Kraken's TradesHistory returns `cursor: {"next": "<token>"}` when more pages
// follow, and omits `cursor` or sets `cursor` / `cursor.next` to null or empty
// on the final page.
Result<std::string> NextTradesCursor(const json& result) {
    const auto it = result.find("cursor");
    if (it == result.end() || it->is_null()) {
        return std::string{};
    }
    if (!it->is_object()) {
        return std::unexpected(
            Malformed("TradesHistory: \"cursor\" is not an object"));
    }
    const auto next = it->find("next");
    if (next == it->end() || next->is_null()) {
        return std::string{};
    }
    if (!next->is_string()) {
        return std::unexpected(
            Malformed("TradesHistory: \"cursor.next\" is not a string"));
    }
    return next->get<std::string>();
}

}  // namespace

Result<std::string> SignKrakenRequest(std::string_view uri_path,
                                      std::string_view nonce,
                                      std::string_view post_data,
                                      std::string_view base64_secret) {
    auto secret = DecodeSecret(base64_secret);
    if (!secret) {
        return std::unexpected(secret.error());
    }
    return SignWithDecodedSecret(uri_path, nonce, post_data, *secret);
}

KrakenTradingVenue::KrakenTradingVenue(
    config::KrakenCredentials credentials,
    std::shared_ptr<data::DataSource> data_source,
    std::vector<types::Symbol> symbols, std::shared_ptr<net::HttpClient> http,
    Options options)
    : mCredentials(std::move(credentials)),
      mDecodedSecret(DecodeSecret(mCredentials.api_secret)),
      mDataSource(std::move(data_source)),
      mHttp(http ? std::move(http) : net::MakeTimedHttpClient()),
      mOptions(std::move(options)),
      mCounterLimiter(mOptions.counter_per_second, mOptions.counter_burst),
      mOrderLimiter(mOptions.orders_per_second, mOptions.order_burst),
      mClientTag(RandomTag()) {
    for (const auto& raw : symbols) {
        auto normalized = types::NormalizeSymbol(raw);
        const types::Symbol sym = normalized ? *normalized : raw;
        mSymbols.push_back(sym);
        mSymbolSet.insert(sym);
        if (const auto parts = types::SplitSymbol(sym); parts && parts->quote) {
            mNativeSymbols.emplace(parts->base + *parts->quote, sym);
            mNativeSymbols.emplace(parts->base + "/" + *parts->quote, sym);
        }
    }
}

KrakenTradingVenue::KrakenTradingVenue(
    config::KrakenCredentials credentials,
    std::shared_ptr<data::DataSource> data_source,
    std::vector<types::Symbol> symbols, std::shared_ptr<net::HttpClient> http)
    : KrakenTradingVenue(std::move(credentials), std::move(data_source),
                         std::move(symbols), std::move(http), Options{}) {}

KrakenTradingVenue::KrakenTradingVenue(
    config::KrakenCredentials credentials,
    std::shared_ptr<data::DataSource> data_source)
    : KrakenTradingVenue(std::move(credentials), std::move(data_source), {},
                         nullptr, Options{}) {}

Result<types::Symbol> KrakenTradingVenue::ResolveSymbol(
    std::string_view native) const {
    if (const auto it = mNativeSymbols.find(std::string(native));
        it != mNativeSymbols.end()) {
        return it->second;
    }
    return data::FromKrakenSymbol(native);
}

Result<std::optional<types::Symbol>> KrakenTradingVenue::OurSymbol(
    std::string_view native, std::string_view source) const {
    auto symbol = ResolveSymbol(native);
    if (!symbol) {
        if (!mSymbolSet.empty()) {
            spdlog::debug("kraken {}: skipping unrecognised pair {}", source,
                          native);
            return std::optional<types::Symbol>{};
        }
        return std::unexpected(Malformed(symbol.error().message));
    }
    if (!IsOurs(*symbol)) {
        return std::optional<types::Symbol>{};
    }
    return std::optional<types::Symbol>{std::move(*symbol)};
}

bool KrakenTradingVenue::IsOurs(const types::Symbol& symbol) const {
    return mSymbolSet.empty() || mSymbolSet.contains(symbol);
}

void KrakenTradingVenue::Remember(const std::string& order_id,
                                  const std::string& client_id) {
    if (order_id.empty() || client_id.empty()) {
        return;
    }
    std::lock_guard lock(mRememberMutex);
    if (!mClientIds.insert_or_assign(order_id, client_id).second) {
        return;
    }
    mRememberOrder.push_back(order_id);
    if (mRememberOrder.size() > kRememberedOrders) {
        mClientIds.erase(mRememberOrder.front());
        mRememberOrder.pop_front();
    }
}

std::string KrakenTradingVenue::ClientIdOf(const std::string& order_id) {
    std::lock_guard lock(mRememberMutex);
    if (const auto it = mClientIds.find(order_id); it != mClientIds.end()) {
        return it->second;
    }
    return {};
}

void KrakenTradingVenue::SetRunId(std::int64_t run_id) {
    if (run_id <= 0) {
        return;
    }
    const std::uint64_t next_seq =
        mNextClientId.load(std::memory_order_relaxed);
    if (!FormatRunClientOrderId(run_id, RunTag(), next_seq,
                                kMaxClientOrderIdLen)) {
        if (!mWarnedRunIdFallback.exchange(true, std::memory_order_relaxed)) {
            spdlog::warn(
                "kraken: run_id {} client order ID at seq {} exceeds "
                "{}-char limit; falling back to random process tag",
                run_id, next_seq, kMaxClientOrderIdLen);
        }
        mRunIdOverflowed.store(true, std::memory_order_relaxed);
        mRunId.store(run_id, std::memory_order_relaxed);
        return;
    }
    mRunIdOverflowed.store(false, std::memory_order_relaxed);
    mRunId.store(run_id, std::memory_order_relaxed);
}

void KrakenTradingVenue::SetSymbolRunId(const types::Symbol& symbol,
                                        std::int64_t run_id) {
    if (symbol.empty() || run_id <= 0) {
        return;
    }
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    const std::uint64_t next_seq =
        mNextClientId.load(std::memory_order_relaxed);
    if (!FormatRunClientOrderId(run_id, RunTag(), next_seq,
                                kMaxClientOrderIdLen) &&
        !mWarnedRunIdFallback.exchange(true, std::memory_order_relaxed)) {
        spdlog::warn(
            "kraken: run_id {} client order ID at seq {} exceeds "
            "{}-char limit; falling back to random process tag",
            run_id, next_seq, kMaxClientOrderIdLen);
    }
    std::lock_guard lock(mRunIdMutex);
    mSymbolRunIds[norm] = run_id;
}

std::string KrakenTradingVenue::ClientOrderIdPrefix() const {
    const std::int64_t run_id = mRunId.load(std::memory_order_relaxed);
    if (run_id > 0 && !mRunIdOverflowed.load(std::memory_order_relaxed)) {
        return FormatRunClientOrderIdPrefix(run_id, RunTag());
    }
    return "kst" + mClientTag;
}

bool KrakenTradingVenue::OwnsClientOrderId(
    std::string_view client_order_id) const {
    // Both forms this process generates: a recorded run's, and the random
    // tag's it falls back to mid-run past 18 characters. The run form starts
    // "kst-" and the tag has no '-', so neither can pass for the other.
    if (const std::int64_t run_id = mRunId.load(std::memory_order_relaxed);
        run_id > 0 && client_order_id.starts_with(
                          FormatRunClientOrderIdPrefix(run_id, RunTag()))) {
        return true;
    }
    {
        std::lock_guard lock(mRunIdMutex);
        for (const auto& [sym, sym_run_id] : mSymbolRunIds) {
            (void)sym;
            if (sym_run_id > 0 &&
                client_order_id.starts_with(
                    FormatRunClientOrderIdPrefix(sym_run_id, RunTag()))) {
                return true;
            }
        }
    }
    return client_order_id.starts_with("kst" + mClientTag);
}

std::string KrakenTradingVenue::NextClientOrderId(
    const types::Symbol& norm_symbol) {
    const std::uint64_t seq =
        mNextClientId.fetch_add(1, std::memory_order_relaxed);
    std::int64_t sym_run_id = 0;
    if (!norm_symbol.empty()) {
        std::lock_guard lock(mRunIdMutex);
        const auto it = mSymbolRunIds.find(norm_symbol);
        if (it != mSymbolRunIds.end()) {
            sym_run_id = it->second;
        }
    }
    if (sym_run_id > 0) {
        if (auto formatted = FormatRunClientOrderId(
                sym_run_id, RunTag(), seq, kMaxClientOrderIdLen)) {
            return *formatted;
        }
        if (!mWarnedRunIdFallback.exchange(true, std::memory_order_relaxed)) {
            spdlog::warn(
                "kraken: run_id {} client order ID at seq {} exceeds "
                "{}-char limit; falling back to random process tag",
                sym_run_id, seq, kMaxClientOrderIdLen);
        }
        return "kst" + mClientTag + std::to_string(seq);
    }
    const std::int64_t run_id = mRunId.load(std::memory_order_relaxed);
    if (run_id > 0 && !mRunIdOverflowed.load(std::memory_order_relaxed)) {
        if (auto formatted = FormatRunClientOrderId(
                run_id, RunTag(), seq, kMaxClientOrderIdLen)) {
            return *formatted;
        }
        mRunIdOverflowed.store(true, std::memory_order_relaxed);
        if (!mWarnedRunIdFallback.exchange(true, std::memory_order_relaxed)) {
            spdlog::warn(
                "kraken: run_id {} client order ID at seq {} exceeds "
                "{}-char limit; falling back to random process tag",
                run_id, seq, kMaxClientOrderIdLen);
        }
    }
    return "kst" + mClientTag + std::to_string(seq);
}

Result<json> KrakenTradingVenue::SendSigned(
    const std::string& method, const char* content_type,
    const std::function<std::string(std::uint64_t, const std::string&)>&
        encode_body,
    CallCost cost) {
    if (mCredentials.api_key.empty()) {
        return MakeError(ErrorCategory::kAuth, "kraken: empty API key");
    }
    if (!mDecodedSecret) {
        return std::unexpected(mDecodedSecret.error());
    }
    util::RateLimiter& limiter =
        cost.bucket == Bucket::kOrder ? mOrderLimiter : mCounterLimiter;
    for (int i = 0; i < cost.tokens; ++i) {
        limiter.Acquire();
    }

    const std::string uri_path = "/0/private/" + method;
    Result<net::HttpResponse> response =
        MakeError(ErrorCategory::kInternal, "not sent");
    {
        std::lock_guard lock(mSendMutex);
        const auto micros = static_cast<std::uint64_t>(std::max<std::int64_t>(
            1, std::chrono::duration_cast<std::chrono::microseconds>(
                   mOptions.clock().time_since_epoch())
                   .count()));
        mLastNonce = std::max(micros, mLastNonce + 1);
        const std::string nonce = std::to_string(mLastNonce);
        const std::string post_data = encode_body(mLastNonce, nonce);
        const std::string sign =
            SignWithDecodedSecret(uri_path, nonce, post_data, *mDecodedSecret);

        net::HttpRequest request;
        request.method = net::HttpMethod::kPost;
        request.url = mOptions.rest_base_url + uri_path;
        request.body = post_data;
        request.headers["Content-Type"] = content_type;
        request.headers["API-Key"] = mCredentials.api_key;
        request.headers["API-Sign"] = sign;
        response = mHttp->Send(request);
    }

    if (!response) {
        if (response.error().category == ErrorCategory::kRateLimit) {
            limiter.Penalize();
        }
        spdlog::debug("kraken {}: {}", method, response.error().ToString());
        return std::unexpected(response.error());
    }
    auto body = util::ParseJson(response->body);
    if (!body) {
        return std::unexpected(body.error());
    }
    if (!body->is_object()) {
        return std::unexpected(Malformed("response is not an object"));
    }
    if (const auto errors = body->find("error");
        errors != body->end() && errors->is_array()) {
        for (const auto& entry : *errors) {
            if (!entry.is_string()) {
                continue;
            }
            const auto code = entry.get<std::string>();
            if (code.empty() || code[0] != 'E') {
                continue;  // 'W' entries are warnings
            }
            const auto category = data::ClassifyKrakenError(code);
            if (category == ErrorCategory::kRateLimit) {
                (code.starts_with("EOrder:") ? mOrderLimiter : limiter)
                    .Penalize();
            }
            return MakeError(category, "kraken " + method + ": " + code,
                             response->status, code);
        }
    }
    const auto result = body->find("result");
    if (result == body->end()) {
        return std::unexpected(Malformed("response has no result"));
    }
    return *result;
}

Result<json> KrakenTradingVenue::SendOnce(const std::string& method,
                                          const Params& params, CallCost cost) {
    return SendSigned(
        method, "application/x-www-form-urlencoded",
        [&](std::uint64_t, const std::string& nonce) {
            Params all;
            all.reserve(params.size() + 1);
            all.emplace_back("nonce", nonce);
            all.insert(all.end(), params.begin(), params.end());
            return FormEncode(all);
        },
        cost);
}

Result<json> KrakenTradingVenue::PostPrivate(const std::string& method,
                                             const Params& params,
                                             CallCost cost, bool idempotent) {
    auto call = [&] { return SendOnce(method, params, cost); };
    if (!idempotent) {
        return call();
    }
    return util::Retry(mOptions.retry, call, mOptions.sleeper);
}

Result<json> KrakenTradingVenue::PostPrivateJson(const std::string& method,
                                                 const json& params,
                                                 CallCost cost,
                                                 bool idempotent) {
    auto call = [&] {
        return SendSigned(
            method, "application/json",
            [&](std::uint64_t nonce_num, const std::string&) {
                json all = params;
                all["nonce"] = nonce_num;
                return all.dump();
            },
            cost);
    };
    if (!idempotent) {
        return call();
    }
    return util::Retry(mOptions.retry, call, mOptions.sleeper);
}

Result<KrakenTradingVenue::Params> KrakenTradingVenue::OrderParams(
    const types::OrderRequest& raw, std::string& client_id,
    types::OrderRequest* ruled_out) {
    if (raw.time_in_force == types::TimeInForce::kDay) {
        return MakeError(ErrorCategory::kUnsupported,
                         "kraken has no day orders; use GTC, IOC or FOK");
    }
    if (raw.type == types::OrderType::kStop &&
        raw.time_in_force != types::TimeInForce::kGtc) {
        return MakeError(ErrorCategory::kUnsupported,
                         "kraken stop orders take no time in force");
    }
    auto symbol = types::NormalizeSymbol(raw.symbol);
    if (!symbol) {
        return std::unexpected(symbol.error());
    }
    if (!mDataSource) {
        return MakeError(ErrorCategory::kInternal,
                         "kraken venue has no data source for symbol rules");
    }
    auto info = mDataSource->GetSymbolInfo(*symbol);
    if (!info) {
        return std::unexpected(info.error());
    }
    types::OrderRequest request = raw;
    request.symbol = *symbol;
    auto ruled = ApplySymbolRules(request, *info);
    if (!ruled) {
        return std::unexpected(ruled.error());
    }
    if (ruled_out) {
        *ruled_out = *ruled;
    }
    auto native = data::ToKrakenSymbol(*symbol);
    if (!native) {
        return std::unexpected(native.error());
    }
    client_id = raw.client_order_id.empty() ? NextClientOrderId(*symbol)
                                            : raw.client_order_id;
    if (!ValidClientOrderId(client_id)) {
        return MakeError(
            ErrorCategory::kInvalidArgument,
            "kraken client order IDs are a UUID or 1-18 letters, digits, '-' "
            "or '_': '" +
                client_id + "'");
    }

    Params params = {
        {"pair", *native},
        {"type", ruled->side == types::Side::kBuy ? "buy" : "sell"}};
    switch (ruled->type) {
        case types::OrderType::kMarket:
            params.emplace_back("ordertype", "market");
            break;
        case types::OrderType::kLimit:
            params.emplace_back("ordertype", "limit");
            params.emplace_back(
                "price", AtScaleOf(*ruled->limit_price, info->tick_size));
            params.emplace_back(
                "timeinforce",
                ruled->time_in_force == types::TimeInForce::kIoc   ? "IOC"
                : ruled->time_in_force == types::TimeInForce::kFok ? "FOK"
                                                                   : "GTC");
            break;
        case types::OrderType::kStop:
            params.emplace_back("ordertype", "stop-loss");
            params.emplace_back("price",
                                AtScaleOf(*ruled->stop_price, info->tick_size));
            break;
    }
    params.emplace_back("volume", AtScaleOf(ruled->quantity, info->lot_size));
    // fciq: the fee in the quote asset on a sell too, where Kraken's default
    // takes it in the base asset. Fills report the fee in the quote asset
    // either way, so this keeps what they say true of the holdings.
    params.emplace_back(
        "oflags", ruled->type == types::OrderType::kLimit && ruled->post_only
                      ? "post,fciq"
                      : "fciq");
    params.emplace_back("cl_ord_id", client_id);
    return params;
}

Result<void> KrakenTradingVenue::TestOrder(const types::OrderRequest& request) {
    std::string client_id;
    auto params = OrderParams(request, client_id);
    if (!params) {
        return std::unexpected(params.error());
    }
    params->emplace_back("validate", "true");
    auto result = PostPrivate("AddOrder", *params, kOrderCall, false);
    if (!result) {
        return std::unexpected(result.error());
    }
    return {};
}

Result<types::OrderStatus> KrakenTradingVenue::LookupClientOrderIn(
    const std::string& method, const char* bucket, const Params& params,
    CallCost cost, const std::string& client_id,
    std::optional<types::Timestamp> not_before) {
    auto result = PostPrivate(method, params, cost, true);
    if (!result) {
        return std::unexpected(result.error());
    }
    const auto map = result->find(bucket);
    if (!result->is_object() || map == result->end() || !map->is_object()) {
        return std::unexpected(
            Malformed(std::string(method) + ": missing \"" + bucket + '"'));
    }
    for (const auto& [order_id, entry] : map->items()) {
        // Require an exact cl_ord_id match so a manual order without cl_ord_id
        // (or a response that ignored the filter) is never mistaken for ours.
        if (OptionalText(entry, "cl_ord_id") != client_id) {
            continue;
        }
        auto parsed = ParseOrder(order_id, entry);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        // Kraken keeps cl_ord_id unique only among open orders; skip an older
        // closed order that reused a caller-supplied client_order_id.
        if (not_before && parsed->created_time.time_since_epoch().count() > 0 &&
            parsed->created_time < *not_before) {
            continue;
        }
        Remember(parsed->order_id, parsed->client_order_id);
        return parsed;
    }
    return MakeError(ErrorCategory::kNotFound,
                     "kraken: no order with cl_ord_id " + client_id);
}

Result<types::OrderStatus> KrakenTradingVenue::LookupClosedClientOrder(
    const std::string& client_id, std::optional<types::Timestamp> not_before,
    std::optional<types::Timestamp> window_start) {
    std::unordered_set<std::string> seen_orders;
    std::size_t ofs = 0;
    for (std::size_t page = 0; page < kMaxClosedOrdersPages; ++page) {
        Params params = {{"cl_ord_id", client_id},
                         {"ofs", std::to_string(ofs)}};
        if (not_before) {
            const std::int64_t start_sec =
                std::max<std::int64_t>(0, types::ToEpochSeconds(*not_before));
            params.emplace_back("start", std::to_string(start_sec));
        }
        auto result =
            PostPrivate("ClosedOrders", params, kClosedOrdersCall, true);
        if (!result) {
            return std::unexpected(result.error());
        }
        const auto map = result->find("closed");
        if (!result->is_object() || map == result->end() || !map->is_object()) {
            return std::unexpected(
                Malformed("ClosedOrders: missing \"closed\""));
        }
        std::optional<std::size_t> total_count;
        if (const auto count_it = result->find("count");
            count_it != result->end() && !count_it->is_null()) {
            auto count = util::JsonDecimal(*count_it);
            if (!count || count->IsNegative() ||
                count->Normalized().Scale() > 0) {
                return std::unexpected(
                    Malformed("ClosedOrders: bad \"count\""));
            }
            total_count = static_cast<std::size_t>(
                count->Rescale(0, types::Rounding::kDown).Mantissa());
        }
        if (map->empty()) {
            break;
        }

        bool any_new = false;
        bool window_covered = false;
        for (const auto& [order_id, entry] : map->items()) {
            any_new |= seen_orders.insert(order_id).second;
            if (!entry.is_object()) {
                return std::unexpected(
                    Malformed("ClosedOrders: entry is not an object"));
            }
            // Require an exact cl_ord_id match so a manual order without
            // cl_ord_id (or a response that ignored the filter) is never
            // mistaken for ours.
            if (OptionalText(entry, "cl_ord_id") == client_id) {
                auto parsed = ParseOrder(order_id, entry);
                if (!parsed) {
                    return std::unexpected(parsed.error());
                }
                // Kraken keeps cl_ord_id unique only among open orders; skip an
                // older closed order that reused a caller-supplied ID.
                if (!not_before ||
                    parsed->created_time.time_since_epoch().count() <= 0 ||
                    parsed->created_time >= *not_before) {
                    Remember(parsed->order_id, parsed->client_order_id);
                    return parsed;
                }
            }
            if (window_start) {
                auto entry_time = ClosedEntryTime(entry);
                if (!entry_time) {
                    return std::unexpected(entry_time.error());
                }
                if (entry_time->time_since_epoch().count() > 0 &&
                    *entry_time < *window_start) {
                    window_covered = true;
                }
            }
        }

        ofs += map->size();
        if (!any_new || window_covered ||
            map->size() < kClosedOrdersPageSize ||
            (total_count && *total_count > 0 && ofs >= *total_count)) {
            break;
        }
    }
    return MakeError(ErrorCategory::kNotFound,
                     "kraken: no order with cl_ord_id " + client_id);
}

Result<types::OrderStatus> KrakenTradingVenue::LookupClientOrder(
    const std::string& client_id, std::optional<types::Timestamp> not_before,
    std::optional<types::Timestamp> window_start) {
    auto open =
        LookupClientOrderIn("OpenOrders", "open", {{"cl_ord_id", client_id}},
                            kOpenOrdersCall, client_id, not_before);
    if (open || open.error().category != ErrorCategory::kNotFound) {
        return open;
    }
    return LookupClosedClientOrder(client_id, not_before,
                                   window_start ? window_start : not_before);
}

Result<types::OrderAcknowledgement> KrakenTradingVenue::PlaceOrder(
    const types::OrderRequest& request) {
    ClearLastPendingPlacement(this);
    std::string client_id;
    types::OrderRequest ruled;
    auto params = OrderParams(request, client_id, &ruled);
    if (!params) {
        return std::unexpected(params.error());
    }
    // Generated `kst-<run_id>-<tag4>-<seq>` (or `kst<tag><seq>`) IDs carry a
    // per-process random tag plus a monotonic counter so they cannot collide
    // with an older closed order; pass `start` / `not_before` only when the
    // caller supplied `client_order_id`, avoiding false misses if the local
    // clock runs ahead of Kraken's, while still bounding later ClosedOrders
    // pages to the 5-minute lookup window.
    const types::Timestamp placed_at = mOptions.clock();
    const types::Timestamp window_start = placed_at - kClosedLookupSlack;
    const std::optional<types::Timestamp> not_before =
        request.client_order_id.empty()
            ? std::nullopt
            : std::optional<types::Timestamp>(window_start);
    auto result = PostPrivate("AddOrder", *params, kOrderCall, false);
    std::optional<types::Error> send_error;
    if (!result) {
        if (!result.error().MayHaveTakenEffect()) {
            return std::unexpected(result.error());
        }
        send_error = result.error();
    } else {
        // AddOrder returns txid and human-readable descr text rather than
        // structured symbol/side/quantity or cl_ord_id (unless echoed), so the
        // direct path checks txid count/format and any echoed cl_ord_id without
        // spending a Starter-tier QueryOrders call; LookUpPlaced checks symbol,
        // side, quantity and cl_ord_id in full.
        auto txids = Member(*result, "txid");
        if (txids && txids->is_array() && !txids->empty() &&
            (*txids)[0].is_string()) {
            if (txids->size() != 1) {
                const std::string why =
                    "AddOrder returned " + std::to_string(txids->size()) +
                    " order IDs for a single order";
                spdlog::error("kraken: order {} acknowledgement mismatch: {}",
                              client_id, why);
                for (const auto& entry : *txids) {
                    if (entry.is_string() &&
                        ValidOrderId(entry.get_ref<const std::string&>())) {
                        const auto id = entry.get<std::string>();
                        if (auto cancelled = CancelOrder(id); !cancelled) {
                            spdlog::warn(
                                "kraken: cannot cancel unexpected order {}: {}",
                                id, cancelled.error().ToString());
                        }
                    }
                }
                return std::unexpected(AckMismatchError("kraken", why));
            }
            const std::string order_id = (*txids)[0].get<std::string>();
            if (!ValidOrderId(order_id)) {
                const std::string why =
                    order_id.empty()
                        ? "venue returned an empty order_id"
                        : "venue returned invalid order_id '" + order_id + "'";
                spdlog::error("kraken: order {} acknowledgement mismatch: {}",
                              client_id, why);
                return std::unexpected(AckMismatchError("kraken", why));
            }
            std::string echoed = OptionalText(*result, "cl_ord_id");
            if (echoed.empty()) {
                if (const auto d = result->find("descr");
                    d != result->end() && d->is_object()) {
                    echoed = OptionalText(*d, "cl_ord_id");
                }
            }
            if (!echoed.empty() && echoed != client_id) {
                const std::string why =
                    "client_order_id mismatch on order " + order_id +
                    ": expected '" + client_id + "', got '" + echoed + "'";
                spdlog::error("kraken: order {} acknowledgement mismatch: {}",
                              client_id, why);
                if (auto cancelled = CancelOrder(order_id); !cancelled) {
                    spdlog::warn(
                        "kraken: cannot cancel mismatched order {}: {}",
                        order_id, cancelled.error().ToString());
                }
                return std::unexpected(AckMismatchError("kraken", why));
            }
            Remember(order_id, client_id);
            return types::OrderAcknowledgement{
                order_id, client_id, types::OrderState::kNew, mOptions.clock()};
        }
        // HTTP 2xx, so Kraken may have placed the order even though its body
        // lacked txid[0]: look it up before reporting a parse error.
        send_error =
            txids ? Malformed("AddOrder: missing txid[0]") : txids.error();
    }

    spdlog::warn(
        "kraken: placing {} ended without an answer ({}); looking it up",
        client_id, send_error->ToString());
    auto looked = LookUpPlaced(
        {client_id},
        [&](const std::string& id) {
            return LookupClientOrder(id, not_before, window_start);
        },
        kLookups, [&] { mOptions.sleeper(kLookupPause); });
    if (const auto& found = looked.found[0]) {
        if (auto bad = CheckPlacedOrder(*found, ruled, client_id, true)) {
            spdlog::error("kraken: order {} acknowledgement mismatch: {}",
                          client_id, *bad);
            if (!found->order_id.empty() && types::IsActive(found->state)) {
                if (auto cancelled = CancelOrder(found->order_id); !cancelled) {
                    spdlog::warn(
                        "kraken: cannot cancel mismatched order {}: {}",
                        found->order_id, cancelled.error().ToString());
                }
            }
            return std::unexpected(AckMismatchError("kraken", *bad));
        }
        return types::OrderAcknowledgement{
            found->order_id, found->client_order_id, found->state,
            types::IsActive(found->state) ? found->created_time
                                          : found->updated_time};
    }
    types::Error error = std::move(*send_error);
    NoteLookup(error, "order " + client_id, looked.failure);
    PendingPlacement pending;
    pending.symbol = ruled.symbol;
    pending.legs.push_back(PendingOrderLeg{
        std::move(ruled), client_id, !request.client_order_id.empty()});
    pending.placed_at = placed_at;
    SetLastPendingPlacement(this, std::move(pending));
    return std::unexpected(std::move(error));
}

std::optional<PendingPlacement> KrakenTradingVenue::LastPendingPlacement()
    const {
    return GetLastPendingPlacement(this);
}

Result<PendingLookupResult> KrakenTradingVenue::LookupPendingPlacement(
    const PendingPlacement& pending) {
    if (pending.legs.empty() || pending.legs[0].client_order_id.empty()) {
        return PendingLookupResult{};
    }
    const auto& leg = pending.legs[0];
    const std::optional<types::Timestamp> window_start =
        pending.placed_at.time_since_epoch().count() > 0
            ? std::optional<types::Timestamp>(pending.placed_at -
                                              kClosedLookupSlack)
            : std::nullopt;
    const std::optional<types::Timestamp> not_before =
        leg.caller_client_id ? window_start : std::nullopt;
    auto found =
        LookupClientOrder(leg.client_order_id, not_before, window_start);
    if (!found) {
        if (found.error().category == ErrorCategory::kNotFound) {
            return PendingLookupResult{};
        }
        return std::unexpected(found.error());
    }
    if (auto bad =
            CheckPlacedOrder(*found, leg.request, leg.client_order_id, true)) {
        spdlog::error("kraken: order {} acknowledgement mismatch: {}",
                      leg.client_order_id, *bad);
        if (!found->order_id.empty() && types::IsActive(found->state)) {
            if (auto cancelled = CancelOrder(found->order_id); !cancelled) {
                spdlog::warn("kraken: cannot cancel mismatched order {}: {}",
                             found->order_id, cancelled.error().ToString());
            }
        }
        return std::unexpected(AckMismatchError("kraken", *bad));
    }
    return PendingLookupResult{{std::move(*found)}};
}

Result<types::OrderStatus> KrakenTradingVenue::ParseOrder(
    const std::string& order_id, const json& order,
    std::optional<types::Symbol> known_symbol) {
    if (!ValidOrderId(order_id)) {
        return std::unexpected(
            Malformed("invalid order ID '" + order_id + "'"));
    }
    auto status_str = TextMember(order, "status");
    auto quantity = DecimalMember(order, "vol");
    auto filled = DecimalMember(order, "vol_exec");
    auto descr = Member(order, "descr");
    if (!status_str) return std::unexpected(status_str.error());
    if (!quantity) return std::unexpected(quantity.error());
    if (quantity->Sign() <= 0) {
        return std::unexpected(Malformed("non-positive order \"vol\""));
    }
    if (!filled) return std::unexpected(filled.error());
    if (filled->Sign() < 0) {
        return std::unexpected(Malformed("negative order \"vol_exec\""));
    }
    if (!descr || !descr->is_object()) {
        return std::unexpected(Malformed("order \"descr\" is not an object"));
    }

    auto raw_side = TextMember(*descr, "type");
    auto raw_type = TextMember(*descr, "ordertype");
    if (!raw_side) return std::unexpected(raw_side.error());
    if (!raw_type) return std::unexpected(raw_type.error());

    types::Symbol symbol;
    if (known_symbol) {
        symbol = std::move(*known_symbol);
    } else {
        auto raw_pair = TextMember(*descr, "pair");
        if (!raw_pair) return std::unexpected(raw_pair.error());
        auto resolved = ResolveSymbol(*raw_pair);
        if (!resolved) {
            return std::unexpected(resolved.error());
        }
        symbol = std::move(*resolved);
    }
    auto side = SideFrom(*raw_side);
    if (!side) {
        return std::unexpected(side.error());
    }
    auto type = OrderTypeFrom(*raw_type);
    if (!type) {
        return std::unexpected(type.error());
    }
    auto tif = TimeInForceFrom(OptionalText(order, "timeinforce"));
    if (!tif) {
        return std::unexpected(tif.error());
    }
    auto state = OrderStateFrom(*status_str, *filled);
    if (!state) {
        return std::unexpected(state.error());
    }

    types::OrderStatus out;
    out.order_id = order_id;
    out.client_order_id = OptionalText(order, "cl_ord_id");
    if (out.client_order_id.empty()) {
        out.client_order_id = ClientIdOf(order_id);
    } else {
        Remember(order_id, out.client_order_id);
    }
    out.symbol = std::move(symbol);
    out.side = *side;
    out.type = *type;
    out.time_in_force = *tif;
    out.quantity = *quantity;
    out.filled_quantity = *filled;
    out.state = *state;

    const auto descr_price = OptionalDecimal(*descr, "price");
    const auto descr_price2 = OptionalDecimal(*descr, "price2");
    const auto root_stop = OptionalDecimal(order, "stopprice");
    if (!descr_price) return std::unexpected(descr_price.error());
    if (!descr_price2) return std::unexpected(descr_price2.error());
    if (!root_stop) return std::unexpected(root_stop.error());
    if (descr_price->Sign() < 0 || descr_price2->Sign() < 0 ||
        root_stop->Sign() < 0) {
        return std::unexpected(Malformed("negative order price"));
    }

    if (*type == types::OrderType::kLimit && descr_price->Sign() > 0) {
        out.limit_price = *descr_price;
    } else if (*type == types::OrderType::kStop) {
        if (descr_price->Sign() > 0) {
            out.stop_price = *descr_price;
        } else if (root_stop->Sign() > 0) {
            out.stop_price = *root_stop;
        }
        if ((*raw_type == "stop-loss-limit" ||
             *raw_type == "take-profit-limit") &&
            descr_price2->Sign() > 0) {
            out.limit_price = *descr_price2;
        }
    }

    if (!filled->IsZero()) {
        const auto root_price = OptionalDecimal(order, "price");
        const auto avg_price = OptionalDecimal(order, "avg_price");
        const auto cost = OptionalDecimal(order, "cost");
        if (!root_price) return std::unexpected(root_price.error());
        if (!avg_price) return std::unexpected(avg_price.error());
        if (!cost) return std::unexpected(cost.error());
        if (root_price->Sign() > 0) {
            out.average_fill_price = *root_price;
        } else if (avg_price->Sign() > 0) {
            out.average_fill_price = *avg_price;
        } else if (cost->Sign() > 0) {
            out.average_fill_price = types::Decimal::Divide(
                *cost, *filled, 8, types::Rounding::kNearest);
        }
    }

    if (order.contains("opentm") && !order["opentm"].is_null()) {
        auto opened = TimestampFromSeconds(order["opentm"], "opentm");
        if (!opened) {
            return std::unexpected(opened.error());
        }
        out.created_time = *opened;
    }
    out.updated_time = out.created_time;
    // Kraken's order response field is `closetm` (while the ClosedOrders
    // request parameter is `closetime`); accept `closetime` as a fallback.
    for (const char* close_key : {"closetm", "closetime"}) {
        if (order.contains(close_key) && !order[close_key].is_null()) {
            auto closed = TimestampFromSeconds(order[close_key], close_key);
            if (!closed) {
                return std::unexpected(closed.error());
            }
            if (closed->time_since_epoch().count() > 0) {
                out.updated_time = *closed;
                break;
            }
        }
    }
    if (const std::string reason = OptionalText(order, "reason");
        !reason.empty()) {
        out.reason = reason;
        // A post-only order that would have taken is accepted and then
        // cancelled by Kraken: refused, as other venues report it, not a
        // cancel anyone asked for.
        if (out.state == types::OrderState::kCancelled && filled->IsZero() &&
            reason.starts_with("Post only")) {
            out.state = types::OrderState::kRejected;
        }
    }
    return out;
}

Result<CancelOutcome> KrakenTradingVenue::CancelOutcomeOf(
    const std::string& order_id) {
    auto order = GetOrder(order_id);
    if (!order) {
        return std::unexpected(order.error());
    }
    switch (order->state) {
        case types::OrderState::kFilled:
            return CancelOutcome::kAlreadyFilled;
        case types::OrderState::kCancelled:
        case types::OrderState::kRejected:
        case types::OrderState::kExpired:
            return CancelOutcome::kAlreadyClosed;
        default:
            return MakeError(
                ErrorCategory::kServer,
                "kraken: order " + order_id + " is still open after a cancel");
    }
}

Result<CancelOutcome> KrakenTradingVenue::ConfirmPendingCancel(
    const std::string& order_id) {
    // GetOrder already retries transient REST and rate-limit failures via
    // mOptions.retry; only active states and kNotFound (read-side lag behind
    // the matching engine) are polled again across kLookupPause. If kNotFound
    // persists after CancelOrder replied pending: true, report kServer rather
    // than kNotFound so callers never treat an in-flight order as gone.
    auto order = GetOrder(order_id);
    for (int retry = 0;
         retry < kLookups &&
         ((order && types::IsActive(order->state)) ||
          (!order && order.error().category == ErrorCategory::kNotFound));
         ++retry) {
        mOptions.sleeper(kLookupPause);
        order = GetOrder(order_id);
    }
    if (!order) {
        if (order.error().category == ErrorCategory::kNotFound) {
            return MakeError(
                ErrorCategory::kServer,
                "kraken: cancel of order " + order_id +
                    " is still pending (order not found in QueryOrders)");
        }
        return std::unexpected(order.error());
    }
    switch (order->state) {
        case types::OrderState::kCancelled:
            return CancelOutcome::kCancelled;
        case types::OrderState::kFilled:
            return CancelOutcome::kAlreadyFilled;
        case types::OrderState::kRejected:
        case types::OrderState::kExpired:
            return CancelOutcome::kAlreadyClosed;
        default:
            return MakeError(
                ErrorCategory::kServer,
                "kraken: cancel of order " + order_id + " is still pending");
    }
}

Result<CancelOutcome> KrakenTradingVenue::CancelOrder(
    const std::string& order_id) {
    if (!ValidOrderId(order_id)) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "kraken: invalid order ID '" + order_id + "'");
    }
    auto result =
        PostPrivate("CancelOrder", {{"txid", order_id}}, kOrderCall, false);
    if (result) {
        if (!result->is_object()) {
            result = std::unexpected(
                Malformed("CancelOrder: result is not an object"));
        } else if (const auto pending = result->find("pending");
                   pending != result->end() && !pending->is_null()) {
            if (!pending->is_boolean()) {
                result = std::unexpected(
                    Malformed("CancelOrder: \"pending\" is not a boolean"));
            } else if (pending->get<bool>()) {
                return ConfirmPendingCancel(order_id);
            }
        }
        if (result) {
            const auto count_it = result->find("count");
            if (count_it == result->end() || count_it->is_null()) {
                result = std::unexpected(
                    Malformed("CancelOrder: missing \"count\""));
            } else if (auto count = util::JsonDecimal(*count_it);
                       !count || count->IsNegative()) {
                result =
                    std::unexpected(Malformed("CancelOrder: bad \"count\""));
            } else if (count->IsZero()) {
                return CancelOutcomeOf(order_id);
            } else {
                return CancelOutcome::kCancelled;
            }
        }
    }
    if (IsUnknownOrderError(result.error())) {
        return CancelOutcomeOf(order_id);
    }
    if (result.error().MayHaveTakenEffect()) {
        auto order = GetOrder(order_id);
        if (order && order->state == types::OrderState::kCancelled) {
            return CancelOutcome::kCancelled;
        }
        if (order && order->state == types::OrderState::kFilled) {
            return CancelOutcome::kAlreadyFilled;
        }
        if (order && !types::IsActive(order->state)) {
            return CancelOutcome::kAlreadyClosed;
        }
    }
    return std::unexpected(result.error());
}

Result<std::vector<std::string>> KrakenTradingVenue::CancelAll() {
    auto open = GetOpenOrders();
    if (!open) {
        return std::unexpected(open.error());
    }
    if (open->empty()) {
        return std::vector<std::string>{};
    }

    std::vector<std::string> cancelled;
    std::optional<types::Error> first_error;
    std::size_t failed = 0;

    const auto record_outcome = [&](const std::string& order_id,
                                    Result<CancelOutcome> outcome) {
        if (!outcome) {
            ++failed;
            if (!first_error) {
                first_error = std::move(outcome.error());
            }
            return;
        }
        if (*outcome == CancelOutcome::kCancelled) {
            cancelled.push_back(order_id);
        }
    };

    const auto cancel_one_by_one = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            const std::string& id = (*open)[i].order_id;
            record_outcome(id, CancelOrder(id));
        }
    };

    for (std::size_t start = 0; start < open->size();
         start += kMaxCancelBatchSize) {
        const std::size_t end =
            std::min(start + kMaxCancelBatchSize, open->size());
        const std::size_t batch_size = end - start;

        json orders_json = json::array();
        for (std::size_t i = start; i < end; ++i) {
            orders_json.push_back((*open)[i].order_id);
        }
        auto result = PostPrivateJson(
            "CancelOrderBatch", json{{"orders", std::move(orders_json)}},
            kOrderCall, false);
        if (!result || !result->is_object()) {
            spdlog::warn(
                "kraken: CancelOrderBatch for {} order(s) failed ({}); "
                "cancelling one by one",
                batch_size,
                !result ? result.error().ToString()
                        : "result is not an object");
            cancel_one_by_one(start, end);
            continue;
        }

        if (const auto pending = result->find("pending");
            pending != result->end() && !pending->is_null()) {
            if (!pending->is_boolean()) {
                spdlog::warn(
                    "kraken: CancelOrderBatch returned non-boolean "
                    "\"pending\"; cancelling one by one");
                cancel_one_by_one(start, end);
                continue;
            }
            if (pending->get<bool>()) {
                for (std::size_t i = start; i < end; ++i) {
                    const std::string& id = (*open)[i].order_id;
                    record_outcome(id, ConfirmPendingCancel(id));
                }
                continue;
            }
        }

        const auto count_it = result->find("count");
        if (count_it == result->end() || count_it->is_null()) {
            spdlog::warn(
                "kraken: CancelOrderBatch missing \"count\"; "
                "cancelling one by one");
            cancel_one_by_one(start, end);
            continue;
        }
        auto count = util::JsonDecimal(*count_it);
        if (!count || count->IsNegative() || count->Normalized().Scale() > 0) {
            spdlog::warn(
                "kraken: CancelOrderBatch returned bad \"count\"; "
                "cancelling one by one");
            cancel_one_by_one(start, end);
            continue;
        }
        const auto cancelled_count = static_cast<std::size_t>(
            count->Rescale(0, types::Rounding::kDown).Mantissa());
        if (cancelled_count > batch_size) {
            spdlog::warn(
                "kraken: CancelOrderBatch count {} exceeds batch size {}; "
                "cancelling one by one",
                cancelled_count, batch_size);
            cancel_one_by_one(start, end);
            continue;
        }
        if (cancelled_count == batch_size) {
            for (std::size_t i = start; i < end; ++i) {
                cancelled.push_back((*open)[i].order_id);
            }
            continue;
        }

        // Partial batch (`0 <= count < batch_size`): inspect each order so
        // orders cancelled by the batch are credited, already-filled/closed
        // orders are skipped without error, and any order still active is
        // cancelled individually.
        std::size_t credited = 0;
        for (std::size_t i = start; i < end; ++i) {
            const std::string& id = (*open)[i].order_id;
            auto order = GetOrder(id);
            if (!order) {
                record_outcome(id, std::unexpected(order.error()));
                continue;
            }
            if (types::IsActive(order->state)) {
                record_outcome(id, CancelOrder(id));
                continue;
            }
            if (order->state == types::OrderState::kCancelled &&
                credited < cancelled_count) {
                ++credited;
                cancelled.push_back(id);
            }
        }
    }

    if (first_error) {
        first_error->message +=
            " (" + std::to_string(failed) + " of " +
            std::to_string(open->size()) + " cancels failed; " +
            std::to_string(cancelled.size()) + " cancelled)";
        return std::unexpected(std::move(*first_error));
    }
    return cancelled;
}

Result<std::vector<types::OrderStatus>> KrakenTradingVenue::GetOpenOrders() {
    auto result = PostPrivate("OpenOrders", {}, kOpenOrdersCall, true);
    if (!result) {
        return std::unexpected(result.error());
    }
    auto open = Member(*result, "open");
    if (!open) {
        return std::unexpected(open.error());
    }
    if (!open->is_object()) {
        return std::unexpected(Malformed("OpenOrders: \"open\" is not a map"));
    }
    std::vector<types::OrderStatus> out;
    for (const auto& [order_id, entry] : open->items()) {
        auto descr = Member(entry, "descr");
        if (!descr || !descr->is_object()) {
            return std::unexpected(
                Malformed("order \"descr\" is not an object"));
        }
        auto raw_pair = TextMember(*descr, "pair");
        if (!raw_pair) {
            return std::unexpected(raw_pair.error());
        }
        auto symbol = OurSymbol(*raw_pair, "OpenOrders");
        if (!symbol) {
            return std::unexpected(symbol.error());
        }
        if (!*symbol) {
            continue;
        }
        auto parsed = ParseOrder(order_id, entry, std::move(**symbol));
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        out.push_back(std::move(*parsed));
    }
    return out;
}

Result<types::OrderStatus> KrakenTradingVenue::GetOrder(
    const std::string& order_id) {
    if (!ValidOrderId(order_id)) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "kraken: invalid order ID '" + order_id + "'");
    }
    auto result = PostPrivate("QueryOrders", {{"txid", order_id}},
                              kQueryOrdersCall, true);
    if (!result) {
        if (IsUnknownOrderError(result.error())) {
            return MakeError(ErrorCategory::kNotFound,
                             "kraken: unknown order " + order_id);
        }
        return std::unexpected(result.error());
    }
    if (!result->is_object()) {
        return std::unexpected(Malformed("QueryOrders is not an object"));
    }
    const auto it = result->find(order_id);
    if (it == result->end()) {
        return MakeError(ErrorCategory::kNotFound,
                         "kraken: unknown order " + order_id);
    }
    return ParseOrder(order_id, *it);
}

Result<std::optional<types::Fill>> KrakenTradingVenue::ParseTrade(
    const std::string& trade_id, const json& trade, const types::Symbol& symbol,
    types::Timestamp time) {
    auto order_id = TextMember(trade, "ordertxid");
    auto raw_side = TextMember(trade, "type");
    auto price = DecimalMember(trade, "price");
    auto quantity = DecimalMember(trade, "vol");
    auto fee = DecimalMember(trade, "fee");
    if (!order_id) return std::unexpected(order_id.error());
    if (!raw_side) return std::unexpected(raw_side.error());
    if (!price) return std::unexpected(price.error());
    if (!quantity) return std::unexpected(quantity.error());
    if (!fee) return std::unexpected(fee.error());

    auto side = SideFrom(*raw_side);
    if (!side) {
        return std::unexpected(side.error());
    }
    types::Liquidity liquidity = types::Liquidity::kTaker;
    if (trade.contains("maker") && !trade["maker"].is_null()) {
        if (!trade["maker"].is_boolean()) {
            return std::unexpected(Malformed("\"maker\" is not a boolean"));
        }
        liquidity = trade["maker"].get<bool>() ? types::Liquidity::kMaker
                                               : types::Liquidity::kTaker;
    }

    std::string bad;
    if (trade_id.empty()) {
        bad = "empty trade ID";
    } else if (!ValidOrderId(*order_id)) {
        bad = order_id->empty() ? "empty ordertxid"
                                : "invalid ordertxid '" + *order_id + "'";
    } else if (price->Sign() <= 0) {
        bad = "non-positive price " + price->ToString();
    } else if (quantity->Sign() <= 0) {
        bad = "non-positive vol " + quantity->ToString();
    } else if (fee->Sign() < 0) {
        bad = "negative fee " + fee->ToString();
    }
    if (!bad.empty()) {
        const std::string bad_key =
            !trade_id.empty()
                ? trade_id
                : ("<empty>:" + *order_id + ":" +
                   std::to_string(types::ToEpochMillis(time)));
        mBadFills.ReportOnce("kraken", bad_key, symbol, bad);
        return std::optional<types::Fill>{};
    }

    // TradesHistory gives `fee` in the pair's quote currency. Kestrel's orders
    // carry `fciq`, so the fee is also taken in it (an order placed elsewhere
    // that sold with Kraken's default paid it in the base asset).
    std::string fee_asset;
    if (const auto parts = types::SplitSymbol(symbol); parts && parts->quote) {
        fee_asset = *parts->quote;
    }

    types::Fill fill;
    fill.fill_id = trade_id;
    fill.order_id = *order_id;
    fill.client_order_id = ClientIdOf(*order_id);
    fill.symbol = symbol;
    fill.side = *side;
    fill.quantity = *quantity;
    fill.price = *price;
    fill.fee = *fee;
    fill.fee_asset = std::move(fee_asset);
    fill.liquidity = liquidity;
    fill.time = time;
    return std::optional<types::Fill>{std::move(fill)};
}

Result<std::vector<types::Fill>> KrakenTradingVenue::GetFills(
    types::Timestamp since) {
    return GetFillsUntilStopped(since, {});
}

Result<std::vector<types::Fill>> KrakenTradingVenue::GetFillsUntilStopped(
    types::Timestamp since, const std::stop_token& stop) {
    return FetchFills(mSymbolSet, mNativeSymbols, since, stop);
}

Result<std::vector<types::Fill>> KrakenTradingVenue::GetFillsForSymbols(
    std::span<const types::Symbol> symbols, types::Timestamp since,
    const std::stop_token& stop) {
    if (symbols.empty()) {
        return GetFillsUntilStopped(since, stop);
    }
    std::set<types::Symbol> symbol_set;
    std::map<std::string, types::Symbol> native_symbols = mNativeSymbols;
    for (const auto& raw : symbols) {
        const types::Symbol sym = types::NormalizeSymbol(raw).value_or(raw);
        symbol_set.insert(sym);
        if (const auto parts = types::SplitSymbol(sym); parts && parts->quote) {
            native_symbols.emplace(parts->base + *parts->quote, sym);
            native_symbols.emplace(parts->base + "/" + *parts->quote, sym);
        }
    }
    return FetchFills(symbol_set, native_symbols, since, stop);
}

Result<std::vector<types::Fill>> KrakenTradingVenue::FetchFills(
    const std::set<types::Symbol>& symbol_set,
    const std::map<std::string, types::Symbol>& native_symbols,
    types::Timestamp since, const std::stop_token& stop) {
    // TradesHistory `start` is in whole seconds (and exclusive for txids); step
    // back 1 second so fractional-second fills at `since` are never cut off,
    // then filter precisely by `fill.time >= since`.
    const std::int64_t start_sec =
        std::max<std::int64_t>(0, types::ToEpochSeconds(since) - 1);

    const auto match_symbol = [&](std::string_view native)
        -> Result<std::optional<types::Symbol>> {
        Result<types::Symbol> resolved = [&]() -> Result<types::Symbol> {
            if (const auto it = native_symbols.find(std::string(native));
                it != native_symbols.end()) {
                return it->second;
            }
            return ResolveSymbol(native);
        }();
        if (!resolved) {
            if (!symbol_set.empty()) {
                spdlog::debug(
                    "kraken TradesHistory: skipping unrecognised pair {}",
                    native);
                return std::optional<types::Symbol>{};
            }
            return std::unexpected(Malformed(resolved.error().message));
        }
        if (!symbol_set.empty() && !symbol_set.contains(*resolved)) {
            return std::optional<types::Symbol>{};
        }
        return std::optional<types::Symbol>{std::move(*resolved)};
    };

    std::vector<types::Fill> out;
    std::set<std::string> seen_trades;
    std::set<std::string> seen_cursors;
    std::string cursor;
    for (;;) {
        if (stop.stop_requested()) {
            return MakeError(ErrorCategory::kInternal, "kraken: cancelled");
        }
        Params params = {{"start", std::to_string(start_sec)},
                         {"limit", std::to_string(kTradesPageSize)},
                         {"with_cursor", "true"}};
        if (!cursor.empty()) {
            params.emplace_back("cursor", cursor);
        }
        auto result =
            PostPrivate("TradesHistory", params, kTradesHistoryCall, true);
        if (!result) {
            return std::unexpected(result.error());
        }
        auto trades = Member(*result, "trades");
        if (!trades) {
            return std::unexpected(trades.error());
        }
        if (!trades->is_object()) {
            return std::unexpected(
                Malformed("TradesHistory: \"trades\" is not a map"));
        }
        // An empty page means no more trades match `(start_sec, ...)`, even if
        // a response still included a trailing `cursor` field.
        if (trades->empty()) {
            break;
        }

        bool any_new = false;
        bool any_at_or_after_since = false;
        for (const auto& [trade_id, row] : trades->items()) {
            const bool is_new = seen_trades.insert(trade_id).second;
            any_new |= is_new;
            auto time_json = Member(row, "time");
            if (!time_json) {
                return std::unexpected(time_json.error());
            }
            auto trade_time = TimestampFromSeconds(*time_json, "time");
            if (!trade_time) {
                return std::unexpected(trade_time.error());
            }
            if (*trade_time < since) {
                continue;
            }
            any_at_or_after_since = true;
            if (!is_new) {
                continue;
            }

            auto raw_pair = TextMember(row, "pair");
            if (!raw_pair) {
                return std::unexpected(raw_pair.error());
            }
            auto symbol = match_symbol(*raw_pair);
            if (!symbol) {
                return std::unexpected(symbol.error());
            }
            if (!*symbol) {
                continue;
            }
            auto fill = ParseTrade(trade_id, row, **symbol, *trade_time);
            if (!fill) {
                return std::unexpected(fill.error());
            }
            if (*fill) {
                out.push_back(std::move(**fill));
            }
        }

        // TradesHistory is newest-first: once an entire page is older than
        // `since`, every later page is older too.
        if (!any_at_or_after_since) {
            break;
        }
        auto next = NextTradesCursor(*result);
        if (!next) {
            return std::unexpected(next.error());
        }
        if (next->empty()) {
            break;
        }
        // Never return a partial `Ok` when more pages remain: callers advance
        // their `since` cursor to the newest fill returned, which would orphan
        // the unread older pages.
        if (!any_new || !seen_cursors.insert(*next).second) {
            return std::unexpected(
                Malformed("TradesHistory cursor did not advance"));
        }
        cursor = std::move(*next);
    }

    std::ranges::sort(out, [](const types::Fill& a, const types::Fill& b) {
        return a.time != b.time ? a.time < b.time : a.fill_id < b.fill_id;
    });
    return out;
}

Result<std::vector<types::Position>> KrakenTradingVenue::GetPositions() {
    return std::vector<types::Position>{};
}

Result<std::vector<types::Balance>> KrakenTradingVenue::GetBalances() {
    auto result = PostPrivate("BalanceEx", {}, kBalanceCall, true);
    if (!result) {
        return std::unexpected(result.error());
    }
    if (!result->is_object()) {
        return std::unexpected(Malformed("BalanceEx is not an object"));
    }

    std::vector<types::Balance> out;
    for (const auto& [raw_asset, row] : result->items()) {
        if (!row.is_object()) {
            return std::unexpected(Malformed("BalanceEx entry for " +
                                             raw_asset + " is not an object"));
        }
        auto total = DecimalMember(row, "balance");
        auto hold = OptionalDecimal(row, "hold_trade");
        auto credit = OptionalDecimal(row, "credit");
        auto credit_used = OptionalDecimal(row, "credit_used");
        if (!total) return std::unexpected(total.error());
        if (!hold) return std::unexpected(hold.error());
        if (!credit) return std::unexpected(credit.error());
        if (!credit_used) return std::unexpected(credit_used.error());

        types::Balance balance;
        balance.asset = data::FromKrakenAsset(raw_asset);
        balance.total = *total;
        balance.locked = *hold;
        balance.available =
            std::max(types::Decimal(), *total + *credit - *credit_used - *hold);
        if (!balance.total.IsZero() || !balance.locked.IsZero() ||
            !balance.available.IsZero()) {
            out.push_back(std::move(balance));
        }
    }
    std::ranges::sort(out, {}, &types::Balance::asset);
    return out;
}

namespace {

Result<KrakenTradingVenue::FeeRate> ParseFeeRate(const json& row) {
    if (!row.is_object()) {
        return std::unexpected(Malformed("TradeVolume fee is not an object"));
    }
    auto percent = DecimalMember(row, "fee");
    auto next_percent = NullableDecimal(row, "nextfee");
    auto next_volume = NullableDecimal(row, "nextvolume");
    if (!percent) return std::unexpected(percent.error());
    if (!next_percent) return std::unexpected(next_percent.error());
    if (!next_volume) return std::unexpected(next_volume.error());
    return KrakenTradingVenue::FeeRate{*percent, *next_percent, *next_volume};
}

}  // namespace

Result<KrakenTradingVenue::Fees> KrakenTradingVenue::GetFees(
    const std::vector<types::Symbol>& symbols) {
    if (symbols.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "kraken fees: no pairs asked for");
    }
    std::string pairs;
    for (const auto& symbol : symbols) {
        auto native = data::ToKrakenSymbol(symbol);
        if (!native) {
            return std::unexpected(native.error());
        }
        pairs += (pairs.empty() ? "" : ",") + *native;
    }
    auto result =
        PostPrivate("TradeVolume", {{"pair", pairs}}, kTradeVolumeCall, true);
    if (!result) {
        return std::unexpected(result.error());
    }
    if (!result->is_object()) {
        return std::unexpected(Malformed("TradeVolume is not an object"));
    }
    auto volume = DecimalMember(*result, "volume");
    if (!volume) {
        return std::unexpected(volume.error());
    }
    Fees out;
    out.volume = *volume;
    out.volume_asset = data::FromKrakenAsset(OptionalText(*result, "currency"));

    // Both maps are keyed by Kraken's pair name ("XXBTZUSD"); `fees_maker`
    // is missing or null when no pair has a maker schedule.
    auto taker = Member(*result, "fees");
    if (!taker) {
        return std::unexpected(taker.error());
    }
    if (!taker->is_object()) {
        return std::unexpected(Malformed("TradeVolume: \"fees\" is not a map"));
    }
    const json no_maker = json::object();
    const auto maker_it = result->find("fees_maker");
    const json& maker = maker_it != result->end() && maker_it->is_object()
                            ? *maker_it
                            : no_maker;
    for (const auto& [native, row] : taker->items()) {
        auto rate = ParseFeeRate(row);
        if (!rate) {
            return std::unexpected(rate.error());
        }
        PairFees pair;
        // A name that does not parse is still worth showing as Kraken wrote
        // it.
        auto symbol = ResolveSymbol(native);
        pair.symbol = symbol ? *symbol : native;
        pair.taker = *rate;
        if (const auto it = maker.find(native); it != maker.end()) {
            auto maker_rate = ParseFeeRate(*it);
            if (!maker_rate) {
                return std::unexpected(maker_rate.error());
            }
            pair.maker = *maker_rate;
        }
        out.pairs.push_back(std::move(pair));
    }
    std::ranges::sort(out.pairs, {}, &PairFees::symbol);
    return out;
}

namespace {

bool JsonBool(const json& obj, const char* key, bool fallback = false) {
    const auto it = obj.find(key);
    return it != obj.end() && it->is_boolean() ? it->get<bool>() : fallback;
}

std::string RedactToken(std::string text, std::string_view token) {
    if (token.empty()) {
        return text;
    }
    std::size_t pos = 0;
    while ((pos = text.find(token, pos)) != std::string::npos) {
        text.replace(pos, token.size(), "<redacted>");
        pos += 10;
    }
    return text;
}

std::string StripUrlQuery(std::string_view url) {
    const auto cut = url.find_first_of("?#");
    return std::string(url.substr(0, cut));
}

Result<types::OrderState> WsOrderStateFrom(
    const std::string& status, const std::string& exec_type,
    const types::Decimal& filled,
    const std::optional<types::Decimal>& order_qty,
    std::optional<types::OrderState> fallback) {
    const auto active_state = [&] {
        if (filled.IsZero()) {
            return types::OrderState::kNew;
        }
        return (order_qty && filled >= *order_qty)
                   ? types::OrderState::kFilled
                   : types::OrderState::kPartiallyFilled;
    };
    if (status == "pending_new" || status == "new") {
        return active_state();
    }
    if (status == "partially_filled") {
        return types::OrderState::kPartiallyFilled;
    }
    if (status == "filled") {
        return types::OrderState::kFilled;
    }
    if (status == "canceled" || status == "cancelled") {
        return types::OrderState::kCancelled;
    }
    if (status == "expired") {
        return types::OrderState::kExpired;
    }
    if (status == "rejected") {
        return types::OrderState::kRejected;
    }
    if (status.empty()) {
        if (exec_type == "trade" && !filled.IsZero()) {
            return (order_qty && filled >= *order_qty)
                       ? types::OrderState::kFilled
                       : types::OrderState::kPartiallyFilled;
        }
        if (exec_type == "pending_new" || exec_type == "new") {
            return active_state();
        }
        if (exec_type == "filled") {
            return types::OrderState::kFilled;
        }
        if (exec_type == "canceled") {
            return types::OrderState::kCancelled;
        }
        if (exec_type == "expired") {
            return types::OrderState::kExpired;
        }
        if (fallback) {
            return *fallback;
        }
    }
    return std::unexpected(
        Malformed("unknown ws order_status \"" + status + "\""));
}

class IxKrakenAuthSocket final : public data::KrakenQuoteSocket {
   public:
    IxKrakenAuthSocket()
        : mState(std::make_shared<State>()),
          mSocket(std::make_unique<ix::WebSocket>()) {}
    ~IxKrakenAuthSocket() override { Stop(); }

    void Start(const std::string& url, Handler handler) override {
        std::lock_guard lock(mMutex);
        if (!mSocket || mState->stopped.load(std::memory_order_acquire)) {
            return;
        }
        mSocket->setUrl(url);
        mSocket->setPingInterval(20);
        mSocket->enableAutomaticReconnection();
        mSocket->setMinWaitBetweenReconnectionRetries(500);
        mSocket->setMaxWaitBetweenReconnectionRetries(30'000);
        mSocket->setOnMessageCallback(
            [state = mState, handler = std::move(handler)](
                const ix::WebSocketMessagePtr& msg) {
                if (state->stopped.load(std::memory_order_acquire)) {
                    return;
                }
                state->handler_thread.store(std::this_thread::get_id(),
                                            std::memory_order_relaxed);
                struct ClearThread {
                    std::shared_ptr<State> state;
                    ~ClearThread() {
                        state->handler_thread.store(std::thread::id{},
                                                    std::memory_order_relaxed);
                    }
                } guard{state};

                if (state->stopped.load(std::memory_order_acquire)) {
                    return;
                }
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
                            "kraken executions ws: error: {} (retries {}, wait "
                            "{} ms)",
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
        if (mSocket && !mState->stopped.load(std::memory_order_acquire)) {
            mSocket->send(text);
        }
    }

    void Close() override {
        std::lock_guard lock(mMutex);
        if (mSocket && !mState->stopped.load(std::memory_order_acquire)) {
            mSocket->close();
        }
    }

    void Stop() override {
        mState->stopped.store(true, std::memory_order_release);
        std::unique_ptr<ix::WebSocket> sock;
        {
            std::lock_guard lock(mMutex);
            sock = std::move(mSocket);
        }
        if (!sock) {
            return;
        }
        if (mState->handler_thread.load(std::memory_order_relaxed) ==
            std::this_thread::get_id()) {
            // Re-entrant Stop() from inside IXWebSocket's own callback thread:
            // joining that thread here would deadlock, so close now and join
            // asynchronously once the callback unwinds.
            sock->disableAutomaticReconnection();
            sock->close();
            std::thread([s = std::move(sock)]() mutable { s->stop(); })
                .detach();
            return;
        }
        sock->stop();
    }

   private:
    struct State {
        std::atomic<std::thread::id> handler_thread{};
        std::atomic<bool> stopped{false};
    };

    std::shared_ptr<State> mState;
    std::mutex mMutex;
    std::unique_ptr<ix::WebSocket> mSocket;
};

std::unique_ptr<data::KrakenQuoteSocket> MakeKrakenAuthSocket() {
    return std::make_unique<IxKrakenAuthSocket>();
}

}  // namespace

class KrakenTradingVenue::ExecutionStream
    : public std::enable_shared_from_this<ExecutionStream> {
   public:
    ExecutionStream(KrakenTradingVenue& venue, std::string url,
                    std::string initial_token, ExecutionCallback callback,
                    std::chrono::milliseconds silence_timeout,
                    std::chrono::milliseconds failure_backoff,
                    std::shared_ptr<data::KrakenQuoteSocket> socket,
                    std::shared_ptr<net::LatencyStats> latency)
        : mVenue(venue),
          mUrl(std::move(url)),
          mLatencyEndpoint("WS " + StripUrlQuery(mUrl) + " executions"),
          mInitialToken(std::move(initial_token)),
          mCallback(std::move(callback)),
          mSilenceTimeout(silence_timeout),
          mFailureBackoff(failure_backoff),
          mSocket(std::move(socket)),
          mLatency(std::move(latency)) {}

    ~ExecutionStream() { Stop(); }

    void Start() {
        if (IsStopped()) {
            return;
        }
        {
            std::lock_guard watch_lock(mWatchMutex);
            if (mStopping) {
                return;
            }
        }
        std::shared_ptr<data::KrakenQuoteSocket> socket;
        {
            std::lock_guard stop_lock(mStopMutex);
            if (mTeardownClaimed || !mSocket) {
                return;
            }
            socket = mSocket;
        }
        socket->Start(
            mUrl, [weak = weak_from_this()](
                      data::KrakenQuoteSocket::Event event,
                      const std::string& text) {
                if (auto self = weak.lock()) {
                    self->OnEvent(event, text);
                }
            });
        if (mSilenceTimeout.count() > 0 || mFailureBackoff.count() > 0) {
            bool stopping = false;
            {
                std::lock_guard watch_lock(mWatchMutex);
                stopping = mStopping;
            }
            if (!stopping && !IsStopped()) {
                std::lock_guard stop_lock(mStopMutex);
                if (!mTeardownClaimed && !mWatchdog.joinable()) {
                    mWatchdog = std::thread([this] { WatchLoop(); });
                }
            }
        }
    }

    void Stop() {
        {
            std::lock_guard lock(mWatchMutex);
            mStopping = true;
            mConnected = false;
            mLive = false;
            mPendingCloseDeadline.reset();
            mBackoffUntil.reset();
        }
        mWatchWake.notify_all();

        const auto self = std::this_thread::get_id();
        bool reentrant = false;
        ExecutionCallback stale_cb;
        {
            std::unique_lock lock(mCallbackMutex);
            mStopped = true;
            reentrant = std::ranges::find(mEventThreads, self) !=
                        mEventThreads.end();
            if (!reentrant) {
                mCallbackDone.wait(lock, [this] {
                    return mActiveEvents == 0 && mActiveCallbacks == 0;
                });
            }
        }

        bool claim_teardown = false;
        std::thread watchdog;
        std::shared_ptr<data::KrakenQuoteSocket> socket;
        {
            std::unique_lock lock(mStopMutex);
            if (!mTeardownClaimed) {
                mTeardownClaimed = true;
                claim_teardown = true;
                watchdog = std::move(mWatchdog);
                socket = std::move(mSocket);
            } else if (!reentrant) {
                mTeardownCv.wait(lock, [this] { return mTeardownDone; });
            }
        }
        if (claim_teardown) {
            if (watchdog.joinable()) {
                watchdog.join();
            }
            if (socket) {
                socket->Stop();
            }
            {
                std::lock_guard lock(mStopMutex);
                mTeardownDone = true;
            }
            mTeardownCv.notify_all();
        }

        if (!reentrant) {
            std::unique_lock lock(mCallbackMutex);
            mCallbackDone.wait(lock, [this] {
                return mActiveEvents == 0 && mActiveCallbacks == 0;
            });
            stale_cb = std::move(mCallback);
        }
    }

    std::uint64_t ReconnectCount() const noexcept {
        return mReconnects.load(std::memory_order_relaxed);
    }

   private:
    struct CachedOrder {
        bool ignored_symbol = false;
        std::optional<types::Symbol> symbol;
        std::optional<types::Side> side;
        std::optional<types::OrderType> type;
        std::string raw_type;
        types::TimeInForce time_in_force = types::TimeInForce::kGtc;
        std::optional<types::Decimal> quantity;
        types::Decimal filled_quantity;
        std::optional<types::Decimal> limit_price;
        std::optional<types::Decimal> stop_price;
        std::optional<types::Decimal> avg_price;
        std::optional<types::OrderState> state;
        std::string client_order_id;
        types::Timestamp created_time{};
    };

    bool IsStopped() const {
        std::lock_guard lock(mCallbackMutex);
        return mStopped;
    }

    void TouchActivity() {
        mLastActivity.store(
            std::chrono::steady_clock::now().time_since_epoch().count());
    }

    bool MarkDisconnected() {
        std::lock_guard lock(mWatchMutex);
        mConnected = false;
        mPendingCloseDeadline.reset();
        const bool emit_down = mLive && !mStopping;
        mLive = false;
        return emit_down;
    }

    void SendSocket(const std::string& payload) {
        std::shared_ptr<data::KrakenQuoteSocket> socket;
        {
            std::lock_guard lock(mStopMutex);
            socket = mSocket;
        }
        if (socket) {
            socket->Send(payload);
        }
    }

    void CloseSocket() {
        std::shared_ptr<data::KrakenQuoteSocket> socket;
        {
            std::lock_guard lock(mStopMutex);
            socket = mSocket;
        }
        if (socket) {
            socket->Close();
        }
    }

    void ClearOrderCache() {
        std::lock_guard lock(mCacheMutex);
        mOrderCache.clear();
        mCacheOrder.clear();
    }

    std::string RedactCurrentToken(std::string text) const {
        std::string token;
        {
            std::lock_guard lock(mCacheMutex);
            token = mLastSentToken;
        }
        return RedactToken(std::move(text), token);
    }

    CachedOrder& LookupOrCreateOrderLocked(const std::string& order_id) {
        auto [it, inserted] = mOrderCache.try_emplace(order_id);
        if (inserted) {
            mCacheOrder.push_back(order_id);
            if (mCacheOrder.size() > kRememberedOrders) {
                mOrderCache.erase(mCacheOrder.front());
                mCacheOrder.pop_front();
            }
        }
        return it->second;
    }

    void Dispatch(const ExecutionUpdate& update) {
        ExecutionCallback cb;
        {
            std::lock_guard lock(mCallbackMutex);
            if (mStopped || !mCallback) {
                return;
            }
            cb = mCallback;
            ++mActiveCallbacks;
        }
        data::CallGuarded("kraken executions ws: callback", cb, update);
        ExecutionCallback stale;
        {
            std::lock_guard lock(mCallbackMutex);
            --mActiveCallbacks;
            if (mStopped && mActiveEvents == 0 && mActiveCallbacks == 0) {
                stale = std::move(mCallback);
            }
        }
        mCallbackDone.notify_all();
    }

    void OnEvent(data::KrakenQuoteSocket::Event event,
                 const std::string& text) {
        const auto self = std::this_thread::get_id();
        {
            std::lock_guard lock(mCallbackMutex);
            if (mStopped) {
                return;
            }
            ++mActiveEvents;
            mEventThreads.push_back(self);
        }
        struct EventGuard {
            ExecutionStream& stream;
            std::thread::id tid;
            ~EventGuard() {
                ExecutionCallback stale;
                {
                    std::lock_guard lock(stream.mCallbackMutex);
                    const auto it = std::ranges::find(stream.mEventThreads,
                                                      tid);
                    if (it != stream.mEventThreads.end()) {
                        stream.mEventThreads.erase(it);
                    }
                    --stream.mActiveEvents;
                    if (stream.mStopped && stream.mActiveEvents == 0 &&
                        stream.mActiveCallbacks == 0) {
                        stale = std::move(stream.mCallback);
                    }
                }
                stream.mCallbackDone.notify_all();
            }
        } guard{*this, self};

        switch (event) {
            case data::KrakenQuoteSocket::Event::kOpen:
                OnOpen();
                break;
            case data::KrakenQuoteSocket::Event::kMessage:
                TouchActivity();
                OnMessage(text);
                break;
            case data::KrakenQuoteSocket::Event::kClose: {
                const bool emit_down = MarkDisconnected();
                ClearOrderCache();
                spdlog::warn("kraken executions ws: closed ({})",
                             RedactCurrentToken(text));
                mWatchWake.notify_all();
                if (emit_down) {
                    Dispatch(ExecutionUpdate{.live = false});
                }
                break;
            }
        }
    }

    void DropWithCatchUp(std::string_view reason) {
        spdlog::warn("kraken executions ws: {}", reason);
        Dispatch(ExecutionUpdate{.catch_up = true});
    }

    void HandleHandshakeFailure(std::string_view prefix,
                                const std::string& detail, bool is_auth) {
        using SteadyClock = std::chrono::steady_clock;
        bool log_error = false;
        bool close_now = false;
        {
            std::lock_guard lock(mWatchMutex);
            if (mStopping) {
                return;
            }
            mConnected = false;
            mLive = false;
            const std::size_t streak = ++mFailureStreak;
            if (is_auth && !mFailureAlerted) {
                mFailureAlerted = true;
                log_error = true;
            }
            if (streak >= 2 && mFailureBackoff.count() > 0) {
                const unsigned shift =
                    static_cast<unsigned>(std::min<std::size_t>(streak - 2, 5));
                const auto max_backoff = std::chrono::milliseconds(30'000);
                const auto scale = std::chrono::milliseconds::rep{1} << shift;
                const auto delay = std::min<std::chrono::milliseconds>(
                    mFailureBackoff * scale, max_backoff);
                const auto deadline = SteadyClock::now() + delay;
                mBackoffUntil = deadline;
                mPendingCloseDeadline = deadline;
            } else {
                mBackoffUntil.reset();
                mPendingCloseDeadline.reset();
                close_now = true;
            }
        }
        if (log_error) {
            spdlog::error("{}: {}", prefix, detail);
        } else {
            spdlog::warn("{}: {}", prefix, detail);
        }
        if (close_now) {
            CloseSocket();
        } else {
            mWatchWake.notify_all();
        }
    }

    void OnOpen() {
        using SteadyClock = std::chrono::steady_clock;
        spdlog::info("kraken executions ws: connected to {}", mUrl);
        ClearOrderCache();
        std::optional<std::string> token;
        bool emit_down = false;
        bool wait_for_backoff = false;
        {
            std::lock_guard lock(mWatchMutex);
            if (mStopping) {
                return;
            }
            if (mOpens++ > 0) {
                mReconnects.fetch_add(1, std::memory_order_relaxed);
            }
            emit_down = std::exchange(mLive, false);
            mConnected = false;
            const auto now = SteadyClock::now();
            if (mBackoffUntil && now < *mBackoffUntil) {
                mPendingCloseDeadline = *mBackoffUntil;
                wait_for_backoff = true;
            } else {
                mBackoffUntil.reset();
                mPendingCloseDeadline.reset();
                if (mInitialToken) {
                    token = std::move(*mInitialToken);
                    mInitialToken.reset();
                }
            }
        }
        mWatchWake.notify_all();
        if (emit_down) {
            Dispatch(ExecutionUpdate{.live = false});
            if (IsStopped()) {
                return;
            }
        }
        if (wait_for_backoff) {
            return;
        }

        if (!token) {
            auto fetched = mVenue.GetWebSocketsToken();
            if (IsStopped()) {
                return;
            }
            if (!fetched) {
                HandleHandshakeFailure(
                    "kraken executions ws: cannot fetch WebSocket token",
                    fetched.error().ToString(),
                    fetched.error().category == ErrorCategory::kAuth);
                return;
            }
            token = std::move(*fetched);
        }
        if (IsStopped()) {
            return;
        }
        {
            std::lock_guard lock(mCacheMutex);
            mLastSentToken = *token;
        }
        TouchActivity();
        {
            std::lock_guard lock(mWatchMutex);
            if (mStopping) {
                return;
            }
            mConnected = true;
        }
        mWatchWake.notify_all();

        const json subscribe = {{"method", "subscribe"},
                                {"params",
                                 {{"channel", "executions"},
                                  {"token", *token},
                                  {"snap_orders", true},
                                  {"snap_trades", false}}}};
        SendSocket(subscribe.dump());
    }

    void WatchLoop() {
        using SteadyClock = std::chrono::steady_clock;
        std::unique_lock lock(mWatchMutex);
        while (!mStopping) {
            std::optional<SteadyClock::time_point> next_wake;
            if (mPendingCloseDeadline) {
                next_wake = *mPendingCloseDeadline;
            }
            if (mConnected && mSilenceTimeout.count() > 0) {
                const SteadyClock::time_point last{
                    SteadyClock::duration{mLastActivity.load()}};
                const auto silence_deadline = last + mSilenceTimeout;
                if (!next_wake || silence_deadline < *next_wake) {
                    next_wake = silence_deadline;
                }
            }
            if (!next_wake) {
                mWatchWake.wait(lock, [this] {
                    return mStopping || mPendingCloseDeadline.has_value() ||
                           (mConnected && mSilenceTimeout.count() > 0);
                });
                continue;
            }
            const auto now = SteadyClock::now();
            if (now < *next_wake) {
                mWatchWake.wait_until(lock, *next_wake);
                continue;
            }
            if (mPendingCloseDeadline && now >= *mPendingCloseDeadline) {
                mPendingCloseDeadline.reset();
                mBackoffUntil.reset();
                lock.unlock();
                CloseSocket();
                lock.lock();
                continue;
            }
            if (mConnected && mSilenceTimeout.count() > 0) {
                const SteadyClock::time_point last{
                    SteadyClock::duration{mLastActivity.load()}};
                if (now >= last + mSilenceTimeout) {
                    spdlog::warn(
                        "kraken executions ws: nothing from Kraken for {} s, "
                        "not even a heartbeat; reconnecting",
                        std::chrono::duration_cast<std::chrono::seconds>(
                            mSilenceTimeout)
                            .count());
                    mConnected = false;
                    mLastActivity.store(now.time_since_epoch().count());
                    lock.unlock();
                    CloseSocket();
                    lock.lock();
                }
            }
        }
    }

    void OnMessage(const std::string& text) {
        auto parsed = util::ParseJson(text);
        if (!parsed) {
            DropWithCatchUp(RedactCurrentToken("unparseable message: " +
                                               parsed.error().message));
            return;
        }
        const json& msg = *parsed;
        if (!msg.is_object()) {
            DropWithCatchUp("message is not a JSON object");
            return;
        }
        if (OptionalText(msg, "method") == "subscribe") {
            if (const auto res = msg.find("result");
                res != msg.end() && res->is_object()) {
                const std::string ch = OptionalText(*res, "channel");
                if (!ch.empty() && ch != "executions") {
                    return;
                }
            }
            if (!JsonBool(msg, "success", false)) {
                std::string err = OptionalText(msg, "error");
                if (err.empty()) {
                    err = "unknown error";
                }
                bool emit_down = false;
                {
                    std::lock_guard lock(mWatchMutex);
                    if (!mStopping) {
                        mLive = false;
                        emit_down = true;
                    }
                }
                if (emit_down) {
                    Dispatch(ExecutionUpdate{.live = false});
                }
                HandleHandshakeFailure(
                    "kraken executions ws: subscription rejected",
                    RedactCurrentToken(std::move(err)), true);
                return;
            }
            bool emit_live = false;
            {
                std::lock_guard lock(mWatchMutex);
                if (!mStopping) {
                    mFailureStreak = 0;
                    mFailureAlerted = false;
                    mBackoffUntil.reset();
                    mPendingCloseDeadline.reset();
                    mLive = true;
                    emit_live = true;
                }
            }
            if (emit_live) {
                Dispatch(ExecutionUpdate{.live = true});
            }
            return;
        }

        if (OptionalText(msg, "channel") != "executions") {
            return;
        }
        const std::string msg_type = OptionalText(msg, "type");
        if (msg_type != "snapshot" && msg_type != "update") {
            DropWithCatchUp("unknown executions type '" + msg_type + "'");
            return;
        }
        const auto data = msg.find("data");
        if (data == msg.end() || !data->is_array()) {
            DropWithCatchUp("executions \"data\" is not an array");
            return;
        }
        const types::Timestamp received = mVenue.mOptions.clock();
        for (const auto& item : *data) {
            if (IsStopped()) {
                return;
            }
            HandleExecutionItem(item, msg_type, received);
        }
    }

    void HandleExecutionItem(const json& item, const std::string& msg_type,
                             types::Timestamp received) {
        if (!item.is_object()) {
            DropWithCatchUp("execution item is not an object");
            return;
        }
        const std::string exec_type = OptionalText(item, "exec_type");
        const std::string order_id = OptionalText(item, "order_id");

        if (!ValidOrderId(order_id)) {
            if (const auto sym_it = item.find("symbol");
                sym_it != item.end() && !sym_it->is_null()) {
                if (!sym_it->is_string()) {
                    DropWithCatchUp("\"symbol\" is not a string");
                    return;
                }
                auto sym = mVenue.OurSymbol(
                    sym_it->get_ref<const std::string&>(), "executions");
                if (sym && !*sym) {
                    return;
                }
                if (exec_type == "trade" && sym && *sym) {
                    types::Timestamp ts = received;
                    if (const auto ts_it = item.find("timestamp");
                        ts_it != item.end() && ts_it->is_string()) {
                        if (auto p = types::ParseIso8601(
                                ts_it->get_ref<const std::string&>())) {
                            ts = *p;
                        }
                    }
                    const std::string exec_id = OptionalText(item, "exec_id");
                    const std::string bad_key =
                        !exec_id.empty()
                            ? exec_id
                            : ("<empty>:" + order_id + ":" +
                               std::to_string(types::ToEpochMillis(ts)));
                    const std::string why =
                        order_id.empty()
                            ? "empty order_id"
                            : ("invalid order_id '" + order_id + "'");
                    mVenue.mBadFills.ReportOnce("kraken", bad_key, **sym, why);
                    Dispatch(ExecutionUpdate{.catch_up = true});
                    return;
                }
            }
            DropWithCatchUp("invalid order_id '" + order_id + "'");
            return;
        }

        // Short-circuit symbol scoping before parsing order/trade fields so an
        // unconfigured pair on the shared account never warns on unfamiliar
        // fields or subsequent symbol-less deltas.
        if (const auto sym_it = item.find("symbol");
            sym_it != item.end() && !sym_it->is_null()) {
            if (!sym_it->is_string()) {
                DropWithCatchUp("\"symbol\" is not a string");
                return;
            }
            auto our_sym = mVenue.OurSymbol(
                sym_it->get_ref<const std::string&>(), "executions");
            if (!our_sym) {
                DropWithCatchUp(our_sym.error().message);
                return;
            }
            std::lock_guard lock(mCacheMutex);
            CachedOrder& cached = LookupOrCreateOrderLocked(order_id);
            if (!*our_sym) {
                cached.ignored_symbol = true;
                return;
            }
            cached.ignored_symbol = false;
            cached.symbol = std::move(**our_sym);
        } else {
            bool uncached = false;
            {
                std::lock_guard lock(mCacheMutex);
                const auto it = mOrderCache.find(order_id);
                if (it != mOrderCache.end() && it->second.ignored_symbol) {
                    return;
                }
                if (it == mOrderCache.end() || !it->second.symbol) {
                    uncached = true;
                }
            }
            if (uncached) {
                DropWithCatchUp("order " + order_id +
                                " delta has no cached symbol");
                return;
            }
        }

        std::optional<types::Timestamp> event_time;
        if (const auto ts_it = item.find("timestamp");
            ts_it != item.end() && !ts_it->is_null()) {
            if (!ts_it->is_string()) {
                DropWithCatchUp("\"timestamp\" is not a string");
                return;
            }
            auto parsed_ts =
                types::ParseIso8601(ts_it->get_ref<const std::string&>());
            if (!parsed_ts) {
                DropWithCatchUp(parsed_ts.error().message);
                return;
            }
            event_time = *parsed_ts;
        }
        const types::Timestamp ts = event_time.value_or(received);

        std::optional<types::Side> parsed_side;
        if (const auto it = item.find("side");
            it != item.end() && !it->is_null()) {
            if (!it->is_string()) {
                DropWithCatchUp("\"side\" is not a string");
                return;
            }
            auto s = SideFrom(it->get<std::string>());
            if (!s) {
                DropWithCatchUp(s.error().message);
                return;
            }
            parsed_side = *s;
        }

        std::optional<types::OrderType> parsed_type;
        std::string parsed_raw_type;
        if (const auto it = item.find("order_type");
            it != item.end() && !it->is_null()) {
            if (!it->is_string()) {
                DropWithCatchUp("\"order_type\" is not a string");
                return;
            }
            parsed_raw_type = it->get<std::string>();
            auto t = OrderTypeFrom(parsed_raw_type);
            if (!t) {
                DropWithCatchUp(t.error().message);
                return;
            }
            parsed_type = *t;
        }

        std::optional<types::TimeInForce> parsed_tif;
        if (const auto it = item.find("time_in_force");
            it != item.end() && !it->is_null()) {
            if (!it->is_string()) {
                DropWithCatchUp("\"time_in_force\" is not a string");
                return;
            }
            auto tif = TimeInForceFrom(it->get<std::string>());
            if (!tif) {
                DropWithCatchUp(tif.error().message);
                return;
            }
            parsed_tif = *tif;
        }

        auto parsed_order_qty = NullableDecimal(item, "order_qty");
        if (!parsed_order_qty) {
            DropWithCatchUp(parsed_order_qty.error().message);
            return;
        }
        if (*parsed_order_qty && (*parsed_order_qty)->Sign() <= 0) {
            DropWithCatchUp("non-positive order_qty");
            return;
        }

        auto parsed_limit_price = NullableDecimal(item, "limit_price");
        if (!parsed_limit_price) {
            DropWithCatchUp(parsed_limit_price.error().message);
            return;
        }
        if (*parsed_limit_price && (*parsed_limit_price)->Sign() < 0) {
            DropWithCatchUp("negative limit_price");
            return;
        }

        std::optional<types::Decimal> parsed_stop_price;
        bool has_stop_field = false;
        if (const auto trig = item.find("triggers");
            trig != item.end() && !trig->is_null()) {
            if (!trig->is_object()) {
                DropWithCatchUp("\"triggers\" is not an object");
                return;
            }
            auto tp = NullableDecimal(*trig, "price");
            if (!tp) {
                DropWithCatchUp(tp.error().message);
                return;
            }
            if (*tp) {
                if ((*tp)->Sign() < 0) {
                    DropWithCatchUp("negative triggers.price");
                    return;
                }
                has_stop_field = true;
                if ((*tp)->Sign() > 0) {
                    parsed_stop_price = **tp;
                }
            }
        }
        if (const auto sp_it = item.find("stop_price");
            sp_it != item.end() && !sp_it->is_null()) {
            auto sp = DecimalMember(item, "stop_price");
            if (!sp) {
                DropWithCatchUp(sp.error().message);
                return;
            }
            if (sp->Sign() < 0) {
                DropWithCatchUp("negative stop_price");
                return;
            }
            has_stop_field = true;
            if (sp->Sign() > 0) {
                parsed_stop_price = *sp;
            }
        }

        auto parsed_cum_qty = NullableDecimal(item, "cum_qty");
        if (!parsed_cum_qty) {
            DropWithCatchUp(parsed_cum_qty.error().message);
            return;
        }
        if (*parsed_cum_qty && (*parsed_cum_qty)->Sign() < 0) {
            DropWithCatchUp("negative cum_qty");
            return;
        }

        auto parsed_avg_price = NullableDecimal(item, "avg_price");
        if (!parsed_avg_price) {
            DropWithCatchUp(parsed_avg_price.error().message);
            return;
        }
        if (*parsed_avg_price && (*parsed_avg_price)->Sign() < 0) {
            DropWithCatchUp("negative avg_price");
            return;
        }

        auto parsed_cum_cost = NullableDecimal(item, "cum_cost");
        if (!parsed_cum_cost) {
            DropWithCatchUp(parsed_cum_cost.error().message);
            return;
        }
        if (*parsed_cum_cost && (*parsed_cum_cost)->Sign() < 0) {
            DropWithCatchUp("negative cum_cost");
            return;
        }

        // Validate trade-specific fields before mutating mOrderCache so an
        // impossible fill is skipped cleanly without corrupting cached state.
        std::string exec_id;
        types::Decimal last_qty;
        types::Decimal last_price;
        types::Decimal total_fee;
        std::string explicit_fee_asset;
        types::Liquidity liquidity = types::Liquidity::kTaker;
        bool bad_trade_fields = false;
        std::string bad_trade_reason;

        if (exec_type == "trade") {
            exec_id = OptionalText(item, "exec_id");
            auto lq = DecimalMember(item, "last_qty");
            auto lp = DecimalMember(item, "last_price");
            if (!lq) {
                DropWithCatchUp(lq.error().message);
                return;
            }
            if (!lp) {
                DropWithCatchUp(lp.error().message);
                return;
            }
            last_qty = *lq;
            last_price = *lp;

            bool negative_fee = false;
            std::string negative_fee_text;
            bool explicit_fee_nonzero = false;
            if (const auto fees_it = item.find("fees");
                fees_it != item.end() && !fees_it->is_null()) {
                if (!fees_it->is_array()) {
                    DropWithCatchUp("\"fees\" is not an array");
                    return;
                }
                for (const auto& fee_entry : *fees_it) {
                    if (!fee_entry.is_object()) {
                        DropWithCatchUp("fee entry is not an object");
                        return;
                    }
                    auto fee_qty = DecimalMember(fee_entry, "qty");
                    if (!fee_qty) {
                        DropWithCatchUp(fee_qty.error().message);
                        return;
                    }
                    if (fee_qty->Sign() < 0 && !negative_fee) {
                        negative_fee = true;
                        negative_fee_text = fee_qty->ToString();
                    }
                    const std::string raw_asset =
                        OptionalText(fee_entry, "asset");
                    const std::string norm_asset =
                        raw_asset.empty() ? std::string{}
                                          : data::FromKrakenAsset(raw_asset);
                    if (!norm_asset.empty()) {
                        if (explicit_fee_asset.empty() ||
                            (!explicit_fee_nonzero && fee_qty->Sign() > 0)) {
                            explicit_fee_asset = norm_asset;
                        } else if (fee_qty->Sign() > 0 &&
                                   norm_asset != explicit_fee_asset) {
                            spdlog::warn(
                                "kraken executions ws: mixed fee assets '{}' "
                                "and '{}' on {}",
                                explicit_fee_asset, norm_asset, exec_id);
                            continue;
                        }
                    }
                    if (fee_qty->Sign() > 0 && !explicit_fee_asset.empty()) {
                        explicit_fee_nonzero = true;
                    }
                    total_fee = total_fee + *fee_qty;
                }
            }

            const std::string liq = OptionalText(item, "liquidity_ind");
            if (liq == "m" || liq == "maker") {
                liquidity = types::Liquidity::kMaker;
            } else if (liq.empty() || liq == "t" || liq == "taker") {
                liquidity = types::Liquidity::kTaker;
            } else {
                DropWithCatchUp("unknown liquidity_ind '" + liq + "'");
                return;
            }

            if (exec_id.empty()) {
                bad_trade_fields = true;
                bad_trade_reason = "empty exec_id";
            } else if (last_price.Sign() <= 0) {
                bad_trade_fields = true;
                bad_trade_reason =
                    "non-positive last_price " + last_price.ToString();
            } else if (last_qty.Sign() <= 0) {
                bad_trade_fields = true;
                bad_trade_reason =
                    "non-positive last_qty " + last_qty.ToString();
            } else if (negative_fee || total_fee.Sign() < 0) {
                bad_trade_fields = true;
                bad_trade_reason =
                    "negative fee " +
                    (negative_fee ? negative_fee_text : total_fee.ToString());
            }
        }

        std::optional<types::Fill> fill_out;
        std::optional<types::OrderStatus> order_out;
        bool need_catch_up = false;
        std::optional<std::string> warn_after_unlock;
        std::optional<std::pair<types::Symbol, std::string>> bad_fill_report;
        {
            std::lock_guard lock(mCacheMutex);
            CachedOrder& cached = LookupOrCreateOrderLocked(order_id);
            if (cached.ignored_symbol) {
                return;
            }
            if (!cached.symbol) {
                warn_after_unlock =
                    "order " + order_id + " delta has no cached symbol";
                need_catch_up = true;
            } else {
                if (msg_type == "update" && event_time && mLatency) {
                    const auto delta = received - *event_time;
                    if (delta >= std::chrono::milliseconds::zero() &&
                        delta <= std::chrono::hours(1)) {
                        mLatency->Record(
                            mLatencyEndpoint,
                            std::chrono::duration_cast<
                                std::chrono::microseconds>(delta),
                            true, 200);
                    } else if (delta < std::chrono::milliseconds::zero() &&
                               delta >= -std::chrono::minutes(1)) {
                        mLatency->Record(mLatencyEndpoint,
                                         std::chrono::microseconds::zero(),
                                         true, 200);
                    }
                }

                if (bad_trade_fields) {
                    bad_fill_report.emplace(*cached.symbol, bad_trade_reason);
                    need_catch_up = true;
                } else {
                    const std::string raw_cid = OptionalText(item, "cl_ord_id");
                    if (!raw_cid.empty()) {
                        cached.client_order_id = raw_cid;
                        mVenue.Remember(order_id, raw_cid);
                    } else if (cached.client_order_id.empty()) {
                        cached.client_order_id = mVenue.ClientIdOf(order_id);
                    }

                    if (parsed_side) {
                        cached.side = parsed_side;
                    }
                    if (parsed_type) {
                        cached.type = parsed_type;
                        cached.raw_type = std::move(parsed_raw_type);
                    }
                    if (parsed_tif) {
                        cached.time_in_force = *parsed_tif;
                    }
                    if (*parsed_order_qty) {
                        cached.quantity = **parsed_order_qty;
                    }
                    if (*parsed_limit_price &&
                        (**parsed_limit_price).Sign() > 0) {
                        cached.limit_price = **parsed_limit_price;
                    }
                    if (has_stop_field && parsed_stop_price) {
                        cached.stop_price = parsed_stop_price;
                    }
                    const types::Decimal prev_filled = cached.filled_quantity;
                    if (*parsed_cum_qty) {
                        cached.filled_quantity = **parsed_cum_qty;
                    } else if (exec_type == "trade") {
                        cached.filled_quantity =
                            cached.filled_quantity + last_qty;
                    }
                    if (*parsed_avg_price && (**parsed_avg_price).Sign() > 0) {
                        cached.avg_price = **parsed_avg_price;
                    } else if (!cached.filled_quantity.IsZero() &&
                               *parsed_cum_cost &&
                               (**parsed_cum_cost).Sign() > 0) {
                        cached.avg_price = types::Decimal::Divide(
                            **parsed_cum_cost, cached.filled_quantity, 8,
                            types::Rounding::kNearest);
                    } else if (exec_type == "trade" &&
                               !cached.filled_quantity.IsZero()) {
                        if (prev_filled.IsZero()) {
                            cached.avg_price = last_price;
                        } else if (cached.avg_price) {
                            cached.avg_price = types::Decimal::Divide(
                                prev_filled * *cached.avg_price +
                                    last_qty * last_price,
                                cached.filled_quantity, 8,
                                types::Rounding::kNearest);
                        }
                    }
                    if (cached.created_time == types::Timestamp{} &&
                        event_time) {
                        cached.created_time = *event_time;
                    }

                    if (exec_type == "trade" && !cached.side) {
                        warn_after_unlock = "trade " + exec_id + " on order " +
                                            order_id + " has no side";
                        need_catch_up = true;
                    } else {
                        if (exec_type == "trade") {
                            std::string fee_asset = explicit_fee_asset;
                            if (fee_asset.empty()) {
                                if (const auto parts =
                                        types::SplitSymbol(*cached.symbol);
                                    parts && parts->quote) {
                                    fee_asset = *parts->quote;
                                }
                            }
                            types::Fill fill;
                            fill.fill_id = exec_id;
                            fill.order_id = order_id;
                            fill.client_order_id = cached.client_order_id;
                            fill.symbol = *cached.symbol;
                            fill.side = *cached.side;
                            fill.quantity = last_qty;
                            fill.price = last_price;
                            fill.fee = total_fee;
                            fill.fee_asset = std::move(fee_asset);
                            fill.liquidity = liquidity;
                            fill.time = ts;
                            fill_out = std::move(fill);
                        }

                        const std::string raw_status =
                            OptionalText(item, "order_status");
                        std::string reason = OptionalText(item, "reason");
                        if (reason.empty()) {
                            reason = OptionalText(item, "cancel_reason");
                        }
                        auto state = WsOrderStateFrom(
                            raw_status, exec_type, cached.filled_quantity,
                            cached.quantity, cached.state);
                        if (!state) {
                            warn_after_unlock = state.error().message;
                            need_catch_up = true;
                        } else if (cached.side && cached.type &&
                                   cached.quantity) {
                            types::OrderState resolved_state = *state;
                            if (resolved_state ==
                                    types::OrderState::kCancelled &&
                                cached.filled_quantity.IsZero() &&
                                reason.starts_with("Post only")) {
                                resolved_state = types::OrderState::kRejected;
                            }
                            cached.state = resolved_state;

                            types::OrderStatus status;
                            status.order_id = order_id;
                            status.client_order_id = cached.client_order_id;
                            status.symbol = *cached.symbol;
                            status.side = *cached.side;
                            status.type = *cached.type;
                            status.time_in_force = cached.time_in_force;
                            status.quantity = *cached.quantity;
                            status.filled_quantity = cached.filled_quantity;
                            if (*cached.type == types::OrderType::kLimit &&
                                cached.limit_price) {
                                status.limit_price = cached.limit_price;
                            } else if (*cached.type ==
                                       types::OrderType::kStop) {
                                status.stop_price = cached.stop_price;
                                if ((cached.raw_type == "stop-loss-limit" ||
                                     cached.raw_type == "take-profit-limit" ||
                                     cached.raw_type ==
                                         "trailing-stop-limit") &&
                                    cached.limit_price) {
                                    status.limit_price = cached.limit_price;
                                }
                            }
                            if (!cached.filled_quantity.IsZero() &&
                                cached.avg_price) {
                                status.average_fill_price = cached.avg_price;
                            }
                            status.state = resolved_state;
                            status.created_time =
                                cached.created_time != types::Timestamp{}
                                    ? cached.created_time
                                    : ts;
                            status.updated_time = ts;
                            if (!reason.empty()) {
                                status.reason = reason;
                            }
                            order_out = std::move(status);
                        } else {
                            warn_after_unlock =
                                "incomplete order fields for " + order_id;
                            need_catch_up = true;
                        }
                    }
                }
            }
        }

        if (bad_fill_report) {
            const std::string bad_key =
                !exec_id.empty()
                    ? exec_id
                    : ("<empty>:" + order_id + ":" +
                       std::to_string(types::ToEpochMillis(ts)));
            mVenue.mBadFills.ReportOnce("kraken", bad_key,
                                        bad_fill_report->first,
                                        bad_fill_report->second);
        }
        if (warn_after_unlock) {
            spdlog::warn("kraken executions ws: {}", *warn_after_unlock);
        }
        if (fill_out || order_out || need_catch_up) {
            Dispatch(ExecutionUpdate{
                .fill = std::move(fill_out),
                .order = std::move(order_out),
                .live = std::nullopt,
                .catch_up = need_catch_up,
            });
        }
    }

    KrakenTradingVenue& mVenue;
    std::string mUrl;
    std::string mLatencyEndpoint;
    std::optional<std::string> mInitialToken;
    ExecutionCallback mCallback;
    std::chrono::milliseconds mSilenceTimeout;
    std::chrono::milliseconds mFailureBackoff;

    std::mutex mStopMutex;
    std::condition_variable mTeardownCv;
    bool mTeardownClaimed = false;
    bool mTeardownDone = false;
    std::shared_ptr<data::KrakenQuoteSocket> mSocket;
    std::thread mWatchdog;

    std::shared_ptr<net::LatencyStats> mLatency;

    mutable std::mutex mCallbackMutex;
    std::condition_variable mCallbackDone;
    bool mStopped = false;
    std::size_t mActiveEvents = 0;
    std::size_t mActiveCallbacks = 0;
    std::vector<std::thread::id> mEventThreads;

    std::mutex mWatchMutex;
    std::condition_variable mWatchWake;
    bool mStopping = false;
    bool mConnected = false;
    bool mLive = false;
    std::uint64_t mOpens = 0;
    std::atomic<std::uint64_t> mReconnects{0};
    std::size_t mFailureStreak = 0;
    bool mFailureAlerted = false;
    std::optional<std::chrono::steady_clock::time_point> mPendingCloseDeadline;
    std::optional<std::chrono::steady_clock::time_point> mBackoffUntil;
    std::atomic<std::chrono::steady_clock::rep> mLastActivity{0};

    mutable std::mutex mCacheMutex;
    std::string mLastSentToken;
    std::unordered_map<std::string, CachedOrder> mOrderCache;
    std::deque<std::string> mCacheOrder;
};

class KrakenTradingVenue::ExecutionSubscription final
    : public data::Subscription {
   public:
    explicit ExecutionSubscription(std::shared_ptr<ExecutionStream> stream)
        : mStream(std::move(stream)) {}
    ~ExecutionSubscription() override { Stop(); }

    void Stop() override {
        if (mStream) {
            mStream->Stop();
        }
    }

    std::uint64_t ReconnectCount() const noexcept override {
        return mStream ? mStream->ReconnectCount() : 0;
    }

   private:
    const std::shared_ptr<ExecutionStream> mStream;
};

KrakenTradingVenue::~KrakenTradingVenue() {
    std::vector<std::shared_ptr<ExecutionStream>> active;
    {
        std::lock_guard lock(mStreamsMutex);
        for (const auto& weak : mStreams) {
            if (auto stream = weak.lock()) {
                active.push_back(std::move(stream));
            }
        }
        mStreams.clear();
    }
    for (const auto& stream : active) {
        stream->Stop();
    }
}

Result<std::string> KrakenTradingVenue::GetWebSocketsToken() {
    auto result = PostPrivate("GetWebSocketsToken", {}, kWsTokenCall, true);
    if (!result) {
        return std::unexpected(result.error());
    }
    if (!result->is_object()) {
        return std::unexpected(
            Malformed("GetWebSocketsToken is not an object"));
    }
    auto token = TextMember(*result, "token");
    if (!token) {
        return std::unexpected(token.error());
    }
    if (token->empty()) {
        return std::unexpected(
            Malformed("GetWebSocketsToken: empty \"token\""));
    }
    return *token;
}

Result<std::unique_ptr<data::Subscription>>
KrakenTradingVenue::StreamExecutions(ExecutionCallback callback) {
    if (!callback) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "kraken: empty execution callback");
    }
    if (mOptions.ws_auth_url.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "kraken: empty ws_auth_url");
    }
    auto token = GetWebSocketsToken();
    if (!token) {
        return std::unexpected(token.error());
    }
    std::unique_ptr<data::KrakenQuoteSocket> raw_socket =
        mOptions.make_socket ? mOptions.make_socket() : MakeKrakenAuthSocket();
    if (!raw_socket) {
        return MakeError(ErrorCategory::kInternal,
                         "kraken: socket factory returned null");
    }
    std::shared_ptr<net::LatencyStats> latency =
        mOptions.latency
            ? mOptions.latency
            : std::shared_ptr<net::LatencyStats>(&net::HttpLatency(),
                                                 [](net::LatencyStats*) {});
    auto stream = std::make_shared<ExecutionStream>(
        *this, mOptions.ws_auth_url, std::move(*token), std::move(callback),
        mOptions.ws_silence_timeout, mOptions.ws_failure_backoff,
        std::move(raw_socket), std::move(latency));
    {
        std::lock_guard lock(mStreamsMutex);
        std::erase_if(mStreams, [](const std::weak_ptr<ExecutionStream>& w) {
            return w.expired();
        });
        mStreams.push_back(stream);
    }
    stream->Start();
    return std::unique_ptr<data::Subscription>(
        std::make_unique<ExecutionSubscription>(std::move(stream)));
}

}  // namespace kestrel::trading
