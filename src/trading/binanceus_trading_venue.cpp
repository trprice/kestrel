#include "kestrel/trading/binanceus_trading_venue.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <limits>
#include <random>
#include <set>

#include "kestrel/data/guarded_callback.hpp"
#include "kestrel/data/symbols.hpp"
#include "kestrel/net/timed_http_client.hpp"
#include "kestrel/trading/client_order_id.hpp"
#include "kestrel/trading/order_recovery.hpp"
#include "kestrel/trading/order_rules.hpp"
#include "kestrel/util/json.hpp"

namespace kestrel::trading {

using nlohmann::json;
using types::ErrorCategory;
using types::MakeError;
using types::Result;

namespace {

// Request weights from the Binance.US API documentation.
constexpr int kAccountWeight = 10;
constexpr int kOpenOrdersWeight = 3;  // with a symbol
constexpr int kOrderWeight = 4;
constexpr int kMyTradesWeight = 20;  // with a symbol, since Jul 30 2026
constexpr int kNewOrderWeight = 1;   // also the test endpoint
constexpr int kCancelWeight = 1;
constexpr int kCancelAllWeight = 1;  // with a symbol

// How long to wait before the second look for an order whose placement or
// cancel ended without a clear answer.
constexpr auto kLookupPause = std::chrono::seconds(1);
// Rounds of lookups by client ID after an unknown outcome.
constexpr int kLookups = 2;
// Clock-skew slack for `not_before` on post-timeout `origClientOrderId`
// lookups so an old order from an earlier run is never mistaken for a new one.
constexpr auto kLookupClockSlack = std::chrono::seconds(60);
constexpr std::size_t kMaxClientOrderIdLen = 36;

// How many order -> symbol entries are kept. A market maker places tens of
// thousands of orders a day; an order that has dropped out is still found, by
// asking each configured symbol.
constexpr std::size_t kRememberedOrders = 10'000;

// Binance accepts client order IDs matching ^[a-zA-Z0-9-_]{1,36}$.
bool ValidClientOrderId(const std::string& id) {
    if (id.empty() || id.size() > 36) {
        return false;
    }
    return std::ranges::all_of(id, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

// `value`, a multiple of `increment`, written with the increment's decimals
// and no more: Binance refuses a price or quantity with more decimals than the
// asset allows (-1111), however many of them are zeros.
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
    for (int i = 0; i < 8; ++i) {
        tag += kAlphabet[pick(device)];
    }
    return tag;
}

// myTrades accepts a startTime/endTime range of at most 24 hours.
constexpr auto kTradeWindow = std::chrono::hours(24);
constexpr std::size_t kTradePage = 1000;

types::Error Malformed(const std::string& what) {
    return MakeError(ErrorCategory::kParse, "binanceus: " + what).error();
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

Result<std::int64_t> IntegerMember(const json& object, const char* key) {
    auto value = Member(object, key);
    if (!value) {
        return std::unexpected(value.error());
    }
    if (value->is_number_unsigned()) {
        const auto u = value->get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(
                    std::numeric_limits<std::int64_t>::max())) {
            return std::unexpected(
                Malformed(std::string("\"") + key + "\" is out of range"));
        }
        return static_cast<std::int64_t>(u);
    }
    if (!value->is_number_integer()) {
        return std::unexpected(
            Malformed(std::string("\"") + key + "\" is not an integer"));
    }
    return value->get<std::int64_t>();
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

// Unknown values are errors, not guesses: an order read wrong would
// mislead the runner's order tracking.
Result<types::Side> SideFrom(const std::string& side) {
    if (side == "BUY") {
        return types::Side::kBuy;
    }
    if (side == "SELL") {
        return types::Side::kSell;
    }
    return std::unexpected(Malformed("unknown order side \"" + side + "\""));
}

Result<types::OrderType> OrderTypeFrom(const std::string& type) {
    if (type == "MARKET") {
        return types::OrderType::kMarket;
    }
    if (type == "LIMIT" || type == "LIMIT_MAKER") {
        return types::OrderType::kLimit;
    }
    if (type == "STOP_LOSS" || type == "STOP_LOSS_LIMIT" ||
        type == "TAKE_PROFIT" || type == "TAKE_PROFIT_LIMIT") {
        return types::OrderType::kStop;
    }
    return std::unexpected(Malformed("unknown order type \"" + type + "\""));
}

// Binance leaves timeInForce out of some orders (market ones), which are GTC
// here; a value it does send must be one of its three.
Result<types::TimeInForce> TimeInForceFrom(const std::string& tif) {
    if (tif.empty() || tif == "GTC") {
        return types::TimeInForce::kGtc;
    }
    if (tif == "IOC") {
        return types::TimeInForce::kIoc;
    }
    if (tif == "FOK") {
        return types::TimeInForce::kFok;
    }
    return std::unexpected(Malformed("unknown time in force \"" + tif + "\""));
}

// A PENDING_CANCEL order is still working, so it reports by what it has
// filled.
types::OrderState OrderStateFrom(const std::string& status,
                                 const types::Decimal& filled) {
    if (status == "FILLED") {
        return types::OrderState::kFilled;
    }
    if (status == "CANCELED") {
        return types::OrderState::kCancelled;
    }
    if (status == "REJECTED") {
        return types::OrderState::kRejected;
    }
    if (status == "EXPIRED" || status == "EXPIRED_IN_MATCH") {
        return types::OrderState::kExpired;
    }
    if (status == "PARTIALLY_FILLED" || !filled.IsZero()) {
        return types::OrderState::kPartiallyFilled;
    }
    return types::OrderState::kNew;
}

Result<types::OrderStatus> ParseOrder(const json& order) {
    auto native = TextMember(order, "symbol");
    auto id = IntegerMember(order, "orderId");
    auto status = TextMember(order, "status");
    auto side = TextMember(order, "side");
    auto quantity = DecimalMember(order, "origQty");
    auto filled = DecimalMember(order, "executedQty");
    if (!native) return std::unexpected(native.error());
    if (!id) return std::unexpected(id.error());
    if (*id <= 0) {
        return std::unexpected(Malformed("non-positive \"orderId\""));
    }
    if (!status) return std::unexpected(status.error());
    if (!side) return std::unexpected(side.error());
    if (!quantity) {
        return std::unexpected(quantity.error());
    }
    if (quantity->Sign() <= 0) {
        return std::unexpected(Malformed("non-positive \"origQty\""));
    }
    if (!filled) {
        return std::unexpected(filled.error());
    }
    if (filled->Sign() < 0) {
        return std::unexpected(Malformed("negative \"executedQty\""));
    }
    auto symbol = data::FromBinanceUSSymbol(*native);
    if (!symbol) {
        return std::unexpected(symbol.error());
    }
    auto parsed_side = SideFrom(*side);
    if (!parsed_side) {
        return std::unexpected(parsed_side.error());
    }
    auto type = TextMember(order, "type");
    if (!type) {
        return std::unexpected(type.error());
    }
    auto parsed_type = OrderTypeFrom(*type);
    if (!parsed_type) {
        return std::unexpected(parsed_type.error());
    }
    auto tif = TimeInForceFrom(OptionalText(order, "timeInForce"));
    if (!tif) {
        return std::unexpected(tif.error());
    }

    types::OrderStatus out;
    out.order_id = std::to_string(*id);
    out.client_order_id = OptionalText(order, "clientOrderId");
    if (order.contains("orderListId") && !order["orderListId"].is_null()) {
        auto list_id = IntegerMember(order, "orderListId");
        if (!list_id) {
            return std::unexpected(list_id.error());
        }
        if (*list_id < -1) {
            return std::unexpected(Malformed("invalid \"orderListId\""));
        }
        if (*list_id >= 0) {
            out.oco_id = std::to_string(*list_id);
        }
    }
    out.symbol = *symbol;
    out.side = *parsed_side;
    out.type = *parsed_type;
    out.time_in_force = *tif;
    out.quantity = *quantity;
    out.filled_quantity = *filled;
    out.state = OrderStateFrom(*status, *filled);

    if (order.contains("price") && !order["price"].is_null()) {
        auto price = DecimalMember(order, "price");
        if (!price) return std::unexpected(price.error());
        if (price->Sign() < 0) {
            return std::unexpected(Malformed("negative \"price\""));
        }
        if (!price->IsZero()) {
            out.limit_price = *price;
        }
    }
    if (order.contains("stopPrice") && !order["stopPrice"].is_null()) {
        auto stop = DecimalMember(order, "stopPrice");
        if (!stop) return std::unexpected(stop.error());
        if (stop->Sign() < 0) {
            return std::unexpected(Malformed("negative \"stopPrice\""));
        }
        if (!stop->IsZero()) {
            out.stop_price = *stop;
        }
    }
    if (!filled->IsZero()) {
        if (auto quote = DecimalMember(order, "cummulativeQuoteQty"); quote) {
            out.average_fill_price = types::Decimal::Divide(
                *quote, *filled, 8, types::Rounding::kNearest);
        }
    }
    if (auto time = IntegerMember(order, "time"); time) {
        out.created_time = types::FromEpochMillis(*time);
    }
    out.updated_time = out.created_time;
    if (auto updated = IntegerMember(order, "updateTime"); updated) {
        out.updated_time = types::FromEpochMillis(*updated);
    }
    return out;
}

struct ParsedTrade {
    std::optional<types::Fill> fill;
    std::string bad_key;
    std::string bad_detail;
    types::Timestamp time{};
};

Result<ParsedTrade> ParseTrade(const json& trade, const std::string& native,
                               const types::Symbol& symbol) {
    auto id = IntegerMember(trade, "id");
    auto order_id = IntegerMember(trade, "orderId");
    auto price = DecimalMember(trade, "price");
    auto quantity = DecimalMember(trade, "qty");
    auto fee = DecimalMember(trade, "commission");
    auto time = IntegerMember(trade, "time");
    auto buyer = Member(trade, "isBuyer");
    auto maker = Member(trade, "isMaker");
    if (!id) return std::unexpected(id.error());
    if (!order_id) return std::unexpected(order_id.error());
    if (!price) return std::unexpected(price.error());
    if (!quantity) return std::unexpected(quantity.error());
    if (!fee) return std::unexpected(fee.error());
    if (!time) return std::unexpected(time.error());
    if (native.empty()) {
        return std::unexpected(Malformed("empty trade symbol"));
    }
    if (!buyer || !buyer->is_boolean()) {
        return std::unexpected(Malformed("\"isBuyer\" is not a boolean"));
    }
    if (!maker || !maker->is_boolean()) {
        return std::unexpected(Malformed("\"isMaker\" is not a boolean"));
    }

    const types::Timestamp ts = types::FromEpochMillis(*time);
    const std::string fill_id =
        *id >= 0 ? (native + ":" + std::to_string(*id))
                 : (native + ":bad:" + std::to_string(*id) + ":" +
                    std::to_string(*order_id) + ":" + std::to_string(*time));
    std::string bad;
    if (*id < 0) {
        bad = "invalid trade id " + std::to_string(*id);
    } else if (*order_id <= 0) {
        bad = "non-positive orderId " + std::to_string(*order_id);
    } else if (price->Sign() <= 0) {
        bad = "non-positive price " + price->ToString();
    } else if (quantity->Sign() <= 0) {
        bad = "non-positive qty " + quantity->ToString();
    } else if (fee->Sign() < 0) {
        bad = "negative commission " + fee->ToString();
    }
    if (!bad.empty()) {
        return ParsedTrade{std::nullopt, fill_id, std::move(bad), ts};
    }

    types::Fill fill;
    // Trade IDs are only unique within a symbol.
    fill.fill_id = fill_id;
    fill.order_id = std::to_string(*order_id);
    fill.symbol = symbol;
    fill.side = buyer->get<bool>() ? types::Side::kBuy : types::Side::kSell;
    fill.quantity = *quantity;
    fill.price = *price;
    fill.fee = *fee;
    fill.fee_asset = OptionalText(trade, "commissionAsset");
    fill.liquidity = maker->get<bool>() ? types::Liquidity::kMaker
                                        : types::Liquidity::kTaker;
    fill.time = ts;
    return ParsedTrade{std::move(fill), {}, {}, ts};
}

}  // namespace

namespace {

std::set<types::Symbol> NormalizeConfigured(
    const std::vector<types::Symbol>& symbols) {
    std::set<types::Symbol> out;
    for (const auto& s : symbols) {
        out.insert(types::NormalizeSymbol(s).value_or(s));
    }
    return out;
}

void ReplaceAll(std::string& text, std::string_view needle,
                std::string_view replacement) {
    if (needle.empty()) {
        return;
    }
    std::size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        text.replace(pos, needle.size(), replacement);
        pos += replacement.size();
    }
}

std::string RedactSecrets(std::string text,
                          const config::BinanceUSCredentials& creds) {
    ReplaceAll(text, creds.api_key, "<redacted>");
    ReplaceAll(text, creds.api_secret, "<redacted>");
    return text;
}

}  // namespace

struct BinanceUSTradingVenue::ExecutionStreamCore {
    BinanceUSTradingVenue* venue = nullptr;
    ExecutionCallback callback;
    std::chrono::milliseconds retry_initial_delay{500};
    std::mutex mutex;
    std::uint64_t connection_gen = 0;
    std::uint64_t next_request_id = 0;
    std::uint64_t consecutive_sub_failures = 0;
    bool connected = false;
    bool subscribed = false;
    bool retried_clock = false;
    bool stopped = false;
    std::string pending_sub_id;
    std::optional<std::int64_t> subscription_id;
    std::unique_ptr<data::BinanceUSWsHost> host;

    void Stop() {
        data::BinanceUSWsHost* host_ptr = nullptr;
        {
            std::lock_guard lock(mutex);
            stopped = true;
            connected = false;
            pending_sub_id.clear();
            host_ptr = host.get();
        }
        if (host_ptr) {
            host_ptr->Stop();
        }
        std::lock_guard lock(mutex);
        subscribed = false;
        subscription_id.reset();
    }

    void EmitLive(bool is_live) {
        {
            std::lock_guard lock(mutex);
            if (stopped) {
                return;
            }
        }
        ExecutionUpdate update;
        update.live = is_live;
        data::CallGuarded("binanceus ws: execution callback", callback, update);
    }

    void EmitCatchUp() {
        {
            std::lock_guard lock(mutex);
            if (stopped) {
                return;
            }
        }
        ExecutionUpdate update;
        update.catch_up = true;
        data::CallGuarded("binanceus ws: execution callback", callback, update);
    }

    void ScheduleReconnect(std::uint64_t gen, std::uint64_t streak) {
        data::BinanceUSWsHost* host_ptr = nullptr;
        std::chrono::milliseconds delay{0};
        {
            std::lock_guard lock(mutex);
            if (stopped || !connected || connection_gen != gen) {
                return;
            }
            if (retry_initial_delay.count() > 0) {
                const auto shift =
                    std::min<std::uint64_t>(streak > 0 ? streak - 1 : 0, 6);
                const auto scaled =
                    retry_initial_delay * (std::int64_t{1} << shift);
                delay = std::min(scaled, std::chrono::milliseconds(30'000));
            }
            host_ptr = host.get();
        }
        if (host_ptr) {
            host_ptr->ReconnectAfter(delay);
        }
    }
};

BinanceUSTradingVenue::BinanceUSTradingVenue(
    config::BinanceUSCredentials credentials,
    std::shared_ptr<data::DataSource> data_source,
    std::vector<types::Symbol> symbols, std::shared_ptr<net::HttpClient> http,
    const BinanceUSApi::Options& options)
    : mCredentials(credentials),
      mDataSource(std::move(data_source)),
      mSymbols(std::move(symbols)),
      mConfiguredSymbols(NormalizeConfigured(mSymbols)),
      mApi(std::move(credentials),
           http ? std::move(http) : net::MakeTimedHttpClient(), options),
      mWsApiUrl(options.ws_api_url),
      mWsSilenceTimeout(options.ws_silence_timeout),
      mWsRetryInitialDelay(options.ws_retry_initial_delay),
      mMakeSocket(options.make_socket),
      mLatency(options.latency ? options.latency : &net::HttpLatency()),
      mClock(options.clock),
      mSleep(options.sleeper),
      mOrderLimiter(options.orders_per_second, options.order_burst),
      mClientTag(RandomTag()) {}

BinanceUSTradingVenue::~BinanceUSTradingVenue() {
    std::vector<std::shared_ptr<ExecutionStreamCore>> active;
    {
        std::lock_guard lock(mStreamsMutex);
        for (const auto& weak : mStreams) {
            if (auto core = weak.lock()) {
                active.push_back(std::move(core));
            }
        }
        mStreams.clear();
    }
    for (const auto& core : active) {
        core->Stop();
    }
}

void BinanceUSTradingVenue::Remember(const std::string& order_id,
                                     const types::Symbol& symbol) {
    std::lock_guard lock(mMutex);
    if (!mOrderSymbols.insert_or_assign(order_id, symbol).second) {
        return;  // already known
    }
    mRememberOrder.push_back(order_id);
    if (mRememberOrder.size() > kRememberedOrders) {
        mOrderSymbols.erase(mRememberOrder.front());
        mRememberOrder.pop_front();
    }
}

void BinanceUSTradingVenue::RememberIfAbsent(const std::string& order_id,
                                             const types::Symbol& symbol) {
    std::lock_guard lock(mMutex);
    if (!mOrderSymbols.try_emplace(order_id, symbol).second) {
        return;  // keep existing placed/adopted symbol mapping
    }
    mRememberOrder.push_back(order_id);
    if (mRememberOrder.size() > kRememberedOrders) {
        mOrderSymbols.erase(mRememberOrder.front());
        mRememberOrder.pop_front();
    }
}

std::optional<types::Symbol> BinanceUSTradingVenue::SymbolOf(
    const std::string& order_id) {
    std::lock_guard lock(mMutex);
    if (auto it = mOrderSymbols.find(order_id); it != mOrderSymbols.end()) {
        return it->second;
    }
    return std::nullopt;
}

void BinanceUSTradingVenue::SetRunId(std::int64_t run_id) {
    if (run_id <= 0) {
        return;
    }
    const std::uint64_t next_seq =
        mNextClientId.load(std::memory_order_relaxed);
    if (!FormatRunClientOrderId(run_id, RunTag(), next_seq,
                                kMaxClientOrderIdLen)) {
        if (!mWarnedRunIdFallback.exchange(true, std::memory_order_relaxed)) {
            spdlog::warn(
                "binanceus: run_id {} client order ID at seq {} exceeds "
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

void BinanceUSTradingVenue::SetSymbolRunId(const types::Symbol& symbol,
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
            "binanceus: run_id {} client order ID at seq {} exceeds "
            "{}-char limit; falling back to random process tag",
            run_id, next_seq, kMaxClientOrderIdLen);
    }
    std::lock_guard lock(mRunIdMutex);
    mSymbolRunIds[norm] = run_id;
}

std::string BinanceUSTradingVenue::ClientOrderIdPrefix() const {
    const std::int64_t run_id = mRunId.load(std::memory_order_relaxed);
    if (run_id > 0 && !mRunIdOverflowed.load(std::memory_order_relaxed)) {
        return FormatRunClientOrderIdPrefix(run_id, RunTag());
    }
    return "kst-" + mClientTag + "-";
}

bool BinanceUSTradingVenue::OwnsClientOrderId(
    std::string_view client_order_id) const {
    // Both forms this process generates: a recorded run's, and the random
    // tag's it falls back to past 36 characters.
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
    return client_order_id.starts_with("kst-" + mClientTag + "-");
}

std::string BinanceUSTradingVenue::NextClientOrderId(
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
                "binanceus: run_id {} client order ID at seq {} exceeds "
                "{}-char limit; falling back to random process tag",
                sym_run_id, seq, kMaxClientOrderIdLen);
        }
        return "kst-" + mClientTag + "-" + std::to_string(seq);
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
                "binanceus: run_id {} client order ID at seq {} exceeds "
                "{}-char limit; falling back to random process tag",
                run_id, seq, kMaxClientOrderIdLen);
        }
    }
    return "kst-" + mClientTag + "-" + std::to_string(seq);
}

Result<BinanceUSApi::Params> BinanceUSTradingVenue::OrderParams(
    const types::OrderRequest& raw, std::string& native, std::string& client_id,
    types::OrderRequest* ruled_out) {
    if (raw.time_in_force == types::TimeInForce::kDay) {
        return MakeError(ErrorCategory::kUnsupported,
                         "binanceus has no day orders; use GTC, IOC or FOK");
    }
    if (raw.type == types::OrderType::kStop &&
        raw.time_in_force != types::TimeInForce::kGtc) {
        return MakeError(ErrorCategory::kUnsupported,
                         "binanceus stop orders take no time in force");
    }
    auto symbol = types::NormalizeSymbol(raw.symbol);
    if (!symbol) {
        return std::unexpected(symbol.error());
    }
    if (!mDataSource) {
        return MakeError(ErrorCategory::kInternal,
                         "binanceus venue has no data source for symbol rules");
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
    auto binance = data::ToBinanceUSSymbol(*symbol);
    if (!binance) {
        return std::unexpected(binance.error());
    }
    native = *binance;
    client_id = raw.client_order_id.empty() ? NextClientOrderId(*symbol)
                                            : raw.client_order_id;
    if (!ValidClientOrderId(client_id)) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "binanceus client order IDs are 1-36 letters, "
                         "digits, '-' or '_': '" +
                             client_id + "'");
    }

    BinanceUSApi::Params params = {
        {"symbol", native},
        {"side", ruled->side == types::Side::kBuy ? "BUY" : "SELL"}};
    switch (ruled->type) {
        case types::OrderType::kMarket:
            params.emplace_back("type", "MARKET");
            break;
        case types::OrderType::kLimit:
            if (ruled->post_only) {
                // Refused with -2010 if it would match at once; no time in
                // force (it is always GTC).
                params.emplace_back("type", "LIMIT_MAKER");
                break;
            }
            params.emplace_back("type", "LIMIT");
            params.emplace_back(
                "timeInForce",
                ruled->time_in_force == types::TimeInForce::kIoc   ? "IOC"
                : ruled->time_in_force == types::TimeInForce::kFok ? "FOK"
                                                                   : "GTC");
            break;
        case types::OrderType::kStop:
            params.emplace_back("type", "STOP_LOSS");
            break;
    }
    params.emplace_back("quantity", AtScaleOf(ruled->quantity, info->lot_size));
    if (ruled->type == types::OrderType::kLimit) {
        params.emplace_back("price",
                            AtScaleOf(*ruled->limit_price, info->tick_size));
    }
    if (ruled->type == types::OrderType::kStop) {
        params.emplace_back("stopPrice",
                            AtScaleOf(*ruled->stop_price, info->tick_size));
    }
    params.emplace_back("newClientOrderId", client_id);
    params.emplace_back("newOrderRespType", "RESULT");
    return params;
}

Result<types::OrderStatus> BinanceUSTradingVenue::LookupClientOrder(
    const std::string& native, const std::string& client_id,
    types::Timestamp placed_local) {
    auto body =
        mApi.Signed(net::HttpMethod::kGet, "/api/v3/order",
                    {{"symbol", native}, {"origClientOrderId", client_id}},
                    kOrderWeight, true);
    if (!body) {
        return std::unexpected(body.error());
    }
    auto order = ParseOrder(*body);
    if (!order) {
        return order;
    }
    const types::Timestamp not_before =
        placed_local.time_since_epoch().count() > 0
            ? placed_local + std::chrono::milliseconds(mApi.ClockOffsetMs()) -
                  kLookupClockSlack
            : types::Timestamp{};
    const types::Timestamp order_time =
        order->created_time != types::Timestamp{} ? order->created_time
                                                  : order->updated_time;
    if (not_before.time_since_epoch().count() > 0 &&
        order_time.time_since_epoch().count() > 0 && order_time < not_before) {
        spdlog::warn(
            "binanceus: ignoring stale order {} for client ID {} (created {}, "
            "expected at or after {})",
            order->order_id, client_id, types::FormatIso8601(order_time),
            types::FormatIso8601(not_before));
        return MakeError(ErrorCategory::kNotFound,
                         "binanceus: client order ID " + client_id +
                             " belongs to an older order (" + order->order_id +
                             ")");
    }
    // The caller remembers the order's symbol once its answer has been
    // checked against the request.
    return order;
}

Result<void> BinanceUSTradingVenue::TestOrder(
    const types::OrderRequest& request) {
    std::string native;
    std::string client_id;
    auto params = OrderParams(request, native, client_id);
    if (!params) {
        return std::unexpected(params.error());
    }
    // Whether Binance counts test orders against the order rate is not
    // documented clearly; counting them here can only err on the safe side.
    mOrderLimiter.Acquire();
    auto body = mApi.Signed(net::HttpMethod::kPost, "/api/v3/order/test",
                            *params, kNewOrderWeight, false);
    if (!body) {
        return std::unexpected(body.error());
    }
    return {};
}

Result<types::OrderAcknowledgement> BinanceUSTradingVenue::PlaceOrder(
    const types::OrderRequest& request) {
    ClearLastPendingPlacement(this);
    std::string native;
    std::string client_id;
    types::OrderRequest ruled;
    auto params = OrderParams(request, native, client_id, &ruled);
    if (!params) {
        return std::unexpected(params.error());
    }
    const auto fail_mismatch =
        [&](const types::OrderStatus& order,
            const std::string& why) -> Result<types::OrderAcknowledgement> {
        spdlog::error("binanceus: order {} acknowledgement mismatch: {}",
                      client_id, why);
        if (!order.order_id.empty() && types::IsActive(order.state)) {
            if (auto cancelled =
                    CancelOrderOnSymbol(order.symbol, order.order_id);
                !cancelled) {
                spdlog::warn("binanceus: cannot cancel mismatched order {}: {}",
                             order.order_id, cancelled.error().ToString());
            }
        }
        return std::unexpected(AckMismatchError("binanceus", why));
    };

    const types::Timestamp placed_local = mClock();
    mOrderLimiter.Acquire();
    auto body = mApi.Signed(net::HttpMethod::kPost, "/api/v3/order", *params,
                            kNewOrderWeight, false);
    std::optional<types::Error> send_error;
    bool non_positive_id = false;
    if (!body) {
        if (!body.error().MayHaveTakenEffect()) {
            return std::unexpected(body.error());  // refused: nothing placed
        }
        send_error = body.error();
    } else {
        auto order = ParseOrder(*body);
        if (order) {
            if (auto bad = CheckPlacedOrder(*order, ruled, client_id, true)) {
                return fail_mismatch(*order, *bad);
            }
            Remember(order->order_id, order->symbol);
            types::OrderAcknowledgement ack{order->order_id,
                                            order->client_order_id,
                                            order->state, order->updated_time};
            if (auto time = IntegerMember(*body, "transactTime"); time) {
                ack.time = types::FromEpochMillis(*time);
            }
            return ack;
        }
        if (auto raw_id = IntegerMember(*body, "orderId");
            raw_id && *raw_id <= 0) {
            non_positive_id = true;
        }
        // HTTP 2xx, so Binance may have placed the order even though its body
        // lacked a required field: force kParse (FromBinanceUSSymbol returns
        // kInvalidArgument) and look it up by client ID before failing.
        types::Error parse_error = order.error();
        parse_error.category = ErrorCategory::kParse;
        send_error = std::move(parse_error);
    }

    // It may have been placed: find out rather than report a refusal or send
    // it again.
    spdlog::warn("binanceus: placing {} {} ({}); looking it up", client_id,
                 body ? "returned an unreadable 2xx response"
                      : "ended without an answer",
                 send_error->ToString());
    auto looked = LookUpPlaced(
        {client_id},
        [&](const std::string& id) {
            return LookupClientOrder(native, id, placed_local);
        },
        kLookups, [&] { mSleep(kLookupPause); });
    if (const auto& found = looked.found[0]) {
        if (auto bad = CheckPlacedOrder(*found, ruled, client_id, true)) {
            return fail_mismatch(*found, *bad);
        }
        Remember(found->order_id, found->symbol);
        // Its creation time is the transactTime a direct answer would have
        // carried.
        return types::OrderAcknowledgement{found->order_id,
                                           found->client_order_id, found->state,
                                           found->created_time};
    }
    if (non_positive_id) {
        spdlog::error("binanceus: order {} acknowledged with non-positive ID",
                      client_id);
        return std::unexpected(
            AckMismatchError("binanceus", send_error->message));
    }
    types::Error error = std::move(*send_error);
    NoteLookup(error, "order " + client_id, looked.failure);
    PendingPlacement pending;
    pending.symbol = ruled.symbol;
    pending.legs.push_back(PendingOrderLeg{
        std::move(ruled), client_id, !request.client_order_id.empty()});
    pending.placed_at = placed_local;
    SetLastPendingPlacement(this, std::move(pending));
    return std::unexpected(std::move(error));
}

namespace {

const std::string* ParamOf(const BinanceUSApi::Params& params,
                           std::string_view key) {
    for (const auto& [name, value] : params) {
        if (name == key) {
            return &value;
        }
    }
    return nullptr;
}

types::OrderAcknowledgement AckOf(const types::OrderStatus& order) {
    return {order.order_id, order.client_order_id, order.state,
            order.updated_time};
}

}  // namespace

std::string BinanceUSTradingVenue::CancelList(const std::string& native,
                                              const std::string& list_id) {
    auto body =
        mApi.Signed(net::HttpMethod::kDelete, "/api/v3/orderList",
                    {{"symbol", native}, {"listClientOrderId", list_id}},
                    kCancelWeight, false);
    if (body) {
        return "it was cancelled";
    }
    spdlog::error("binanceus: cannot cancel OCO {}: {}", list_id,
                  body.error().ToString());
    return "it could not be cancelled (" + body.error().ToString() +
           ") and may still rest";
}

Result<types::OcoAcknowledgement> BinanceUSTradingVenue::PlaceOco(
    const types::OcoRequest& request) {
    ClearLastPendingPlacement(this);
    const bool sell = request.side == types::Side::kSell;
    if (request.limit_price.Sign() <= 0 || request.stop_price.Sign() <= 0 ||
        (sell ? request.limit_price <= request.stop_price
              : request.limit_price >= request.stop_price)) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         sell ? "a sell OCO's limit must be above its stop"
                              : "a buy OCO's limit must be below its stop");
    }
    // Each leg rounded and checked as PlaceOrder would.
    types::OrderRequest limit_leg;
    limit_leg.symbol = request.symbol;
    limit_leg.side = request.side;
    limit_leg.type = types::OrderType::kLimit;
    limit_leg.quantity = request.quantity;
    limit_leg.limit_price = request.limit_price;
    limit_leg.post_only = true;
    types::OrderRequest stop_leg = limit_leg;
    stop_leg.type = types::OrderType::kStop;
    stop_leg.limit_price.reset();
    stop_leg.stop_price = request.stop_price;
    stop_leg.post_only = false;
    std::string native;
    std::string limit_id;
    std::string stop_id;
    types::OrderRequest ruled_limit;
    types::OrderRequest ruled_stop;
    auto limit_params = OrderParams(limit_leg, native, limit_id, &ruled_limit);
    if (!limit_params) {
        return std::unexpected(limit_params.error());
    }
    auto stop_params = OrderParams(stop_leg, native, stop_id, &ruled_stop);
    if (!stop_params) {
        return std::unexpected(stop_params.error());
    }
    const std::string* quantity = ParamOf(*limit_params, "quantity");
    const std::string* price = ParamOf(*limit_params, "price");
    const std::string* stop_price = ParamOf(*stop_params, "stopPrice");
    if (!quantity || !price || !stop_price) {
        return MakeError(ErrorCategory::kInternal,
                         "binanceus: OCO legs missing a price or quantity");
    }
    // Again on the tick: rounding can bring prices a tick apart together,
    // which Binance would refuse less clearly.
    if (const auto limit = types::Decimal::Parse(*price),
        stop = types::Decimal::Parse(*stop_price);
        !limit || !stop || (sell ? *limit <= *stop : *limit >= *stop)) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "an OCO's limit " + *price + " and stop " +
                             *stop_price + " are not apart on the tick");
    }
    const std::string list_id = NextClientOrderId(ruled_limit.symbol);
    const auto verify_legs =
        [&](const types::OrderStatus& lim,
            const types::OrderStatus& stp) -> std::optional<types::Error> {
        std::optional<std::string> bad =
            CheckPlacedOrder(lim, ruled_limit, limit_id, true);
        if (!bad) {
            bad = CheckPlacedOrder(stp, ruled_stop, stop_id, true);
        }
        if (!bad && lim.order_id == stp.order_id) {
            bad =
                "OCO limit and stop legs share order_id '" + lim.order_id + "'";
        }
        if (!bad && lim.oco_id != stp.oco_id) {
            bad = "OCO limit and stop legs have mismatched orderListId ('" +
                  lim.oco_id + "' vs '" + stp.oco_id + "')";
        }
        if (!bad) {
            return std::nullopt;
        }
        spdlog::error("binanceus: OCO {} acknowledgement mismatch: {}", list_id,
                      *bad);
        std::string cancelled_key;
        for (const auto* leg : {&lim, &stp}) {
            const std::string key = leg->symbol + '\n' + leg->order_id;
            if (!leg->order_id.empty() && key != cancelled_key &&
                types::IsActive(leg->state)) {
                cancelled_key = key;
                if (auto cancelled =
                        CancelOrderOnSymbol(leg->symbol, leg->order_id);
                    !cancelled) {
                    spdlog::warn(
                        "binanceus: cannot cancel mismatched OCO leg {}: {}",
                        leg->order_id, cancelled.error().ToString());
                }
            }
        }
        return AckMismatchError("binanceus", *bad);
    };

    const BinanceUSApi::Params params = {{"symbol", native},
                                         {"side", sell ? "SELL" : "BUY"},
                                         {"quantity", *quantity},
                                         {"price", *price},
                                         {"stopPrice", *stop_price},
                                         {"listClientOrderId", list_id},
                                         {"limitClientOrderId", limit_id},
                                         {"stopClientOrderId", stop_id},
                                         {"newOrderRespType", "RESULT"}};
    // Two orders towards the order rate.
    const types::Timestamp placed_local = mClock();
    mOrderLimiter.Acquire();
    mOrderLimiter.Acquire();
    auto body = mApi.Signed(net::HttpMethod::kPost, "/api/v3/order/oco", params,
                            kNewOrderWeight, false);
    if (!body) {
        if (!body.error().MayHaveTakenEffect()) {
            return std::unexpected(body.error());  // refused: nothing placed
        }
        spdlog::warn(
            "binanceus: placing OCO {} ended without an answer ({}); looking "
            "up its legs",
            list_id, body.error().ToString());
        auto looked = LookUpPlaced(
            {limit_id, stop_id},
            [&](const std::string& id) {
                return LookupClientOrder(native, id, placed_local);
            },
            kLookups, [&] { mSleep(kLookupPause); });
        const auto& found = looked.found;
        if (looked.AllFound()) {
            if (auto mismatch = verify_legs(*found[0], *found[1])) {
                return std::unexpected(std::move(*mismatch));
            }
            Remember(found[0]->order_id, found[0]->symbol);
            Remember(found[1]->order_id, found[1]->symbol);
            return types::OcoAcknowledgement{AckOf(*found[0]),
                                             AckOf(*found[1])};
        }
        types::Error error = body.error();
        if (found[0] || found[1]) {
            // A pair is placed as a whole: it exists and holds the quantity,
            // but cannot be tracked without both legs. Take it down, so the
            // caller can place again what it was told failed.
            error.message += " (OCO " + list_id + " was placed: its " +
                             (found[0] ? "limit " + found[0]->order_id
                                       : "stop " + found[1]->order_id) +
                             " rests, but the other leg could not be found; " +
                             CancelList(native, list_id) + ")";
        } else {
            NoteLookup(error, "OCO " + list_id, looked.failure);
        }
        PendingPlacement pending;
        pending.symbol = ruled_limit.symbol;
        pending.is_oco = true;
        pending.oco_list_client_id = list_id;
        pending.legs.push_back(
            PendingOrderLeg{std::move(ruled_limit), limit_id, false});
        pending.legs.push_back(
            PendingOrderLeg{std::move(ruled_stop), stop_id, false});
        pending.placed_at = placed_local;
        SetLastPendingPlacement(this, std::move(pending));
        return std::unexpected(std::move(error));
    }
    // The legs' reports: the LIMIT_MAKER and the STOP_LOSS.
    std::optional<types::OrderStatus> limit;
    std::optional<types::OrderStatus> stop;
    if (body->contains("orderReports") && (*body)["orderReports"].is_array()) {
        for (const json& report : (*body)["orderReports"]) {
            auto order = ParseOrder(report);
            if (!order) {
                continue;
            }
            if (order->type == types::OrderType::kLimit) {
                limit = *order;
            } else if (order->type == types::OrderType::kStop) {
                stop = *order;
            }
        }
    }
    if (!limit || !stop) {
        // Placed, but the answer is not one we can read: find the legs it
        // did not report, as after an unknown outcome (a leg can take a
        // moment to show).
        spdlog::warn("binanceus: OCO {} placed; looking up its legs", list_id);
        std::vector<std::string> missing;
        if (!limit) {
            missing.push_back(limit_id);
        }
        if (!stop) {
            missing.push_back(stop_id);
        }
        auto looked = LookUpPlaced(
            missing,
            [&](const std::string& id) {
                return LookupClientOrder(native, id, placed_local);
            },
            kLookups, [&] { mSleep(kLookupPause); });
        for (std::size_t i = 0; i < missing.size(); ++i) {
            if (looked.found[i]) {
                (missing[i] == limit_id ? limit : stop) = *looked.found[i];
            }
        }
        if (!limit || !stop) {
            // Not tracked without both legs: take it down. kServer tells the
            // caller the pair may still rest if the cancel failed, so a
            // strategy reconciles GetOpenOrders before placing again.
            PendingPlacement pending;
            pending.symbol = ruled_limit.symbol;
            pending.is_oco = true;
            pending.oco_list_client_id = list_id;
            pending.legs.push_back(
                PendingOrderLeg{std::move(ruled_limit), limit_id, false});
            pending.legs.push_back(
                PendingOrderLeg{std::move(ruled_stop), stop_id, false});
            pending.placed_at = placed_local;
            SetLastPendingPlacement(this, std::move(pending));
            return MakeError(
                ErrorCategory::kServer,
                "binanceus: OCO " + list_id +
                    " was placed but its legs could not be read; " +
                    CancelList(native, list_id));
        }
    }
    if (auto mismatch = verify_legs(*limit, *stop)) {
        return std::unexpected(std::move(*mismatch));
    }
    Remember(limit->order_id, limit->symbol);
    Remember(stop->order_id, stop->symbol);
    types::OcoAcknowledgement ack{AckOf(*limit), AckOf(*stop)};
    if (auto time = IntegerMember(*body, "transactionTime"); time) {
        ack.limit.time = ack.stop.time = types::FromEpochMillis(*time);
    }
    return ack;
}

std::optional<PendingPlacement>
BinanceUSTradingVenue::LastPendingPlacement() const {
    return GetLastPendingPlacement(this);
}

Result<PendingLookupResult> BinanceUSTradingVenue::LookupPendingPlacement(
    const PendingPlacement& pending) {
    if (pending.legs.empty()) {
        return PendingLookupResult{};
    }
    auto native = data::ToBinanceUSSymbol(pending.symbol);
    if (!native) {
        return std::unexpected(native.error());
    }
    PendingLookupResult out;
    for (const auto& leg : pending.legs) {
        if (leg.client_order_id.empty()) {
            return PendingLookupResult{};
        }
        auto found =
            LookupClientOrder(*native, leg.client_order_id, pending.placed_at);
        if (!found) {
            if (found.error().category == ErrorCategory::kNotFound) {
                continue;
            }
            return std::unexpected(found.error());
        }
        if (auto bad =
                CheckPlacedOrder(*found, leg.request, leg.client_order_id,
                                 true)) {
            spdlog::error("binanceus: order {} acknowledgement mismatch: {}",
                          leg.client_order_id, *bad);
            if (!found->order_id.empty() && types::IsActive(found->state)) {
                if (auto cancelled =
                        CancelOrderOnSymbol(found->symbol, found->order_id);
                    !cancelled) {
                    spdlog::warn(
                        "binanceus: cannot cancel mismatched order {}: {}",
                        found->order_id, cancelled.error().ToString());
                }
            }
            return std::unexpected(AckMismatchError("binanceus", *bad));
        }
        out.found.push_back(std::move(*found));
    }
    if (pending.is_oco) {
        if (out.found.size() != pending.legs.size()) {
            out.found.clear();
            return out;
        }
        if (out.found.size() == 2) {
            std::optional<std::string> bad;
            if (out.found[0].order_id == out.found[1].order_id) {
                bad = "OCO limit and stop legs share order_id '" +
                      out.found[0].order_id + "'";
            } else if (out.found[0].oco_id != out.found[1].oco_id) {
                bad = "OCO limit and stop legs have mismatched orderListId ('" +
                      out.found[0].oco_id + "' vs '" + out.found[1].oco_id +
                      "')";
            }
            if (bad) {
                spdlog::error("binanceus: OCO {} acknowledgement mismatch: {}",
                              pending.oco_list_client_id, *bad);
                return std::unexpected(AckMismatchError("binanceus", *bad));
            }
        }
    }
    for (const auto& found : out.found) {
        Remember(found.order_id, found.symbol);
    }
    return out;
}

Result<CancelOutcome> BinanceUSTradingVenue::CancelOutcomeOf(
    const types::Symbol& symbol, const std::string& order_id) {
    auto order = GetOrder(symbol, order_id);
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
            return MakeError(ErrorCategory::kServer,
                             "binanceus: order " + order_id +
                                 " is still open after a cancel");
    }
}

Result<CancelOutcome> BinanceUSTradingVenue::CancelOrderOnSymbol(
    const types::Symbol& symbol, const std::string& order_id) {
    auto native = data::ToBinanceUSSymbol(symbol);
    if (!native) {
        return std::unexpected(native.error());
    }
    auto body = mApi.Signed(net::HttpMethod::kDelete, "/api/v3/order",
                            {{"symbol", *native}, {"orderId", order_id}},
                            kCancelWeight, false);
    if (body) {
        return CancelOutcome::kCancelled;
    }
    if (body.error().category == ErrorCategory::kNotFound) {
        // -2011: not open any more (or never was). Which is it?
        return CancelOutcomeOf(symbol, order_id);
    }
    if (body.error().MayHaveTakenEffect()) {
        auto order = GetOrder(symbol, order_id);
        if (order && order->state == types::OrderState::kCancelled) {
            return CancelOutcome::kCancelled;
        }
        if (order && order->state == types::OrderState::kFilled) {
            return CancelOutcome::kAlreadyFilled;
        }
        if (order && !types::IsActive(order->state)) {
            return CancelOutcome::kAlreadyClosed;  // rejected or expired
        }
    }
    return std::unexpected(body.error());
}

Result<CancelOutcome> BinanceUSTradingVenue::CancelOrder(
    const std::string& order_id) {
    auto symbol = SymbolOf(order_id);
    if (!symbol) {
        // Placed before this process started: find its symbol first.
        auto order = GetOrder(order_id);
        if (!order) {
            return std::unexpected(order.error());
        }
        symbol = order->symbol;
    }
    return CancelOrderOnSymbol(*symbol, order_id);
}

Result<std::vector<std::string>> BinanceUSTradingVenue::CancelAll() {
    // Every symbol is tried even when one fails: this is what a kill switch
    // calls, and one bad symbol must not leave the others' orders working.
    std::vector<std::string> cancelled;
    std::optional<types::Error> first_failure;
    std::string failures;
    const auto fail = [&](const types::Symbol& symbol, types::Error error) {
        failures +=
            (failures.empty() ? "" : "; ") + symbol + ": " + error.ToString();
        if (!first_failure) {
            first_failure = std::move(error);
        }
    };
    for (const auto& symbol : mSymbols) {
        auto native = data::ToBinanceUSSymbol(symbol);
        if (!native) {
            fail(symbol, native.error());
            continue;
        }
        auto body = mApi.Signed(net::HttpMethod::kDelete, "/api/v3/openOrders",
                                {{"symbol", *native}}, kCancelAllWeight, false);
        if (!body) {
            if (body.error().category != ErrorCategory::kNotFound) {
                fail(symbol, body.error());
            }
            continue;  // kNotFound is -2011: nothing open on this symbol
        }
        if (!body->is_array()) {
            fail(symbol, Malformed("openOrders cancel is not an array"));
            continue;
        }
        for (const auto& row : *body) {
            // Order lists come back with their own shape; only plain orders
            // are counted.
            if (auto id = IntegerMember(row, "orderId"); id) {
                cancelled.push_back(std::to_string(*id));
            }
        }
    }
    if (first_failure) {
        // The category of the first failure, and everything in the message:
        // what failed, and what was cancelled regardless.
        types::Error error = std::move(*first_failure);
        error.message = "binanceus: cancel all failed for " + failures +
                        " (cancelled " + std::to_string(cancelled.size()) +
                        " order(s) on the other symbols";
        for (const auto& id : cancelled) {
            error.message += " " + id;
        }
        error.message += ")";
        return std::unexpected(std::move(error));
    }
    return cancelled;
}

Result<std::vector<types::OrderStatus>> BinanceUSTradingVenue::GetOpenOrders() {
    std::vector<types::OrderStatus> out;
    for (const auto& symbol : mSymbols) {
        auto native = data::ToBinanceUSSymbol(symbol);
        if (!native) {
            return std::unexpected(native.error());
        }
        auto body = mApi.Signed(net::HttpMethod::kGet, "/api/v3/openOrders",
                                {{"symbol", *native}}, kOpenOrdersWeight, true);
        if (!body) {
            return std::unexpected(body.error());
        }
        if (!body->is_array()) {
            return std::unexpected(Malformed("openOrders is not an array"));
        }
        for (const auto& row : *body) {
            auto order = ParseOrder(row);
            if (!order) {
                return std::unexpected(order.error());
            }
            Remember(order->order_id, order->symbol);
            out.push_back(std::move(*order));
        }
    }
    return out;
}

Result<types::OrderStatus> BinanceUSTradingVenue::GetOrder(
    std::string_view symbol, std::string_view order_id) {
    if (symbol.empty()) {
        return GetOrder(std::string(order_id));
    }
    auto normalized = types::NormalizeSymbol(symbol);
    if (!normalized) {
        return std::unexpected(normalized.error());
    }
    auto native = data::ToBinanceUSSymbol(*normalized);
    if (!native) {
        return std::unexpected(native.error());
    }
    auto body = mApi.Signed(
        net::HttpMethod::kGet, "/api/v3/order",
        {{"symbol", *native}, {"orderId", std::string(order_id)}},
        kOrderWeight, true);
    if (!body) {
        return std::unexpected(body.error());
    }
    auto order = ParseOrder(*body);
    if (!order) {
        return std::unexpected(order.error());
    }
    RememberIfAbsent(order->order_id, order->symbol);
    return order;
}

Result<types::OrderStatus> BinanceUSTradingVenue::GetOrder(
    const std::string& order_id) {
    std::vector<types::Symbol> candidates;
    {
        std::lock_guard lock(mMutex);
        if (auto it = mOrderSymbols.find(order_id); it != mOrderSymbols.end()) {
            candidates.push_back(it->second);
        }
    }
    // An order this process never saw (placed before a restart, say) could be
    // on any symbol it trades.
    if (candidates.empty()) {
        candidates = mSymbols;
    }

    for (const auto& symbol : candidates) {
        auto order = GetOrder(symbol, order_id);
        if (!order) {
            if (order.error().category == ErrorCategory::kNotFound) {
                continue;  // not on this symbol
            }
            return std::unexpected(order.error());
        }
        return order;
    }
    return MakeError(ErrorCategory::kNotFound,
                     "binanceus: unknown order " + order_id);
}

Result<std::vector<types::Fill>> BinanceUSTradingVenue::GetFills(
    types::Timestamp since) {
    return GetFillsUntilStopped(since, {});
}

Result<std::vector<types::Fill>> BinanceUSTradingVenue::GetFillsUntilStopped(
    types::Timestamp since, const std::stop_token& stop) {
    return FetchFills(mSymbols, since, stop);
}

Result<std::vector<types::Fill>> BinanceUSTradingVenue::GetFillsForSymbols(
    std::span<const types::Symbol> symbols, types::Timestamp since,
    const std::stop_token& stop) {
    if (symbols.empty()) {
        return GetFillsUntilStopped(since, stop);
    }
    std::vector<types::Symbol> target;
    target.reserve(symbols.size());
    std::set<types::Symbol> seen;
    for (const auto& raw : symbols) {
        const types::Symbol norm = types::NormalizeSymbol(raw).value_or(raw);
        if (seen.insert(norm).second) {
            target.push_back(norm);
        }
    }
    return FetchFills(target, since, stop);
}

Result<std::vector<types::Fill>> BinanceUSTradingVenue::FetchFills(
    std::span<const types::Symbol> symbols, types::Timestamp since,
    const std::stop_token& stop) {
    const auto now =
        mClock() + std::chrono::milliseconds(
                       std::max<std::int64_t>(0, mApi.ClockOffsetMs()));
    std::vector<types::Fill> out;

    for (const auto& symbol : symbols) {
        if (stop.stop_requested()) {
            return MakeError(ErrorCategory::kInternal, "binanceus: cancelled");
        }
        auto native = data::ToBinanceUSSymbol(symbol);
        if (!native) {
            return std::unexpected(native.error());
        }
        std::set<std::int64_t> seen;
        types::Timestamp start = since;
        while (start <= now) {
            if (stop.stop_requested()) {
                return MakeError(ErrorCategory::kInternal,
                                 "binanceus: cancelled");
            }
            const auto end =
                std::min(now, types::Timestamp(start + kTradeWindow -
                                               std::chrono::milliseconds(1)));
            auto body = mApi.Signed(
                net::HttpMethod::kGet, "/api/v3/myTrades",
                {{"symbol", *native},
                 {"startTime", std::to_string(types::ToEpochMillis(start))},
                 {"endTime", std::to_string(types::ToEpochMillis(end))},
                 {"limit", std::to_string(kTradePage)}},
                kMyTradesWeight, true);
            if (!body) {
                return std::unexpected(body.error());
            }
            if (!body->is_array()) {
                return std::unexpected(Malformed("myTrades is not an array"));
            }

            types::Timestamp last_time = start;
            for (const auto& row : *body) {
                auto id = IntegerMember(row, "id");
                if (!id) {
                    return std::unexpected(id.error());
                }
                auto parsed = ParseTrade(row, *native, symbol);
                if (!parsed) {
                    return std::unexpected(parsed.error());
                }
                last_time = std::max(last_time, parsed->time);
                if (!parsed->fill) {
                    mBadFills.ReportOnce("binanceus", parsed->bad_key, symbol,
                                         parsed->bad_detail);
                    seen.insert(*id);
                    continue;
                }
                if (seen.insert(*id).second) {
                    out.push_back(std::move(*parsed->fill));
                }
            }

            if (body->size() >= kTradePage) {
                // A full page: the window has more. Continue from the last
                // trade's time (ties are dropped by `seen`); if all trades on
                // the page shared `start`, step forward 1 ms.
                start = last_time > start
                            ? last_time
                            : start + std::chrono::milliseconds(1);
            } else {
                start = end + std::chrono::milliseconds(1);
            }
        }
    }
    std::ranges::stable_sort(out,
                             [](const types::Fill& a, const types::Fill& b) {
                                 return a.time < b.time;
                             });
    return out;
}

Result<std::vector<types::Position>> BinanceUSTradingVenue::GetPositions() {
    return std::vector<types::Position>{};
}

Result<std::vector<types::Balance>> BinanceUSTradingVenue::GetBalances() {
    auto body = mApi.Signed(net::HttpMethod::kGet, "/api/v3/account", {},
                            kAccountWeight, true);
    if (!body) {
        return std::unexpected(body.error());
    }
    auto balances = Member(*body, "balances");
    if (!balances) {
        return std::unexpected(balances.error());
    }
    if (!balances->is_array()) {
        return std::unexpected(Malformed("balances is not an array"));
    }
    std::vector<types::Balance> out;
    for (const auto& row : *balances) {
        auto asset = TextMember(row, "asset");
        auto free = DecimalMember(row, "free");
        auto locked = DecimalMember(row, "locked");
        if (!asset) return std::unexpected(asset.error());
        if (!free) return std::unexpected(free.error());
        if (!locked) return std::unexpected(locked.error());
        types::Balance balance;
        balance.asset = *asset;
        balance.available = *free;
        balance.locked = *locked;
        balance.total = *free + *locked;
        if (!balance.total.IsZero()) {
            out.push_back(std::move(balance));
        }
    }
    return out;
}

class BinanceUSTradingVenue::ExecutionSubscription final
    : public data::Subscription {
   public:
    explicit ExecutionSubscription(std::shared_ptr<ExecutionStreamCore> core)
        : mCore(std::move(core)) {}

    ~ExecutionSubscription() override { Stop(); }

    void Stop() override {
        if (mCore) {
            mCore->Stop();
        }
    }

    std::uint64_t ReconnectCount() const noexcept override {
        return mCore && mCore->host ? mCore->host->ReconnectCount() : 0;
    }

   private:
    std::shared_ptr<ExecutionStreamCore> mCore;
};

namespace {

Result<types::OrderStatus> ParseExecutionReportOrder(
    const json& ev, const types::Symbol& symbol) {
    auto id = IntegerMember(ev, "i");
    auto side_str = TextMember(ev, "S");
    auto type_str = TextMember(ev, "o");
    auto qty = DecimalMember(ev, "q");
    auto filled = DecimalMember(ev, "z");
    auto status_str = TextMember(ev, "X");
    if (!id) return std::unexpected(id.error());
    if (*id <= 0) {
        return std::unexpected(Malformed("non-positive \"i\" (orderId)"));
    }
    if (!side_str) return std::unexpected(side_str.error());
    if (!type_str) return std::unexpected(type_str.error());
    if (!qty) return std::unexpected(qty.error());
    if (qty->Sign() <= 0) {
        return std::unexpected(Malformed("non-positive \"q\" (origQty)"));
    }
    if (!filled) return std::unexpected(filled.error());
    if (filled->Sign() < 0) {
        return std::unexpected(Malformed("negative \"z\" (executedQty)"));
    }
    if (!status_str) return std::unexpected(status_str.error());
    if (*status_str != "NEW" && *status_str != "PENDING_NEW" &&
        *status_str != "PARTIALLY_FILLED" && *status_str != "FILLED" &&
        *status_str != "CANCELED" && *status_str != "PENDING_CANCEL" &&
        *status_str != "REJECTED" && *status_str != "EXPIRED" &&
        *status_str != "EXPIRED_IN_MATCH") {
        return std::unexpected(
            Malformed("unknown order status \"" + *status_str + "\""));
    }

    auto side = SideFrom(*side_str);
    if (!side) return std::unexpected(side.error());
    auto type = OrderTypeFrom(*type_str);
    if (!type) return std::unexpected(type.error());
    auto tif = TimeInForceFrom(OptionalText(ev, "f"));
    if (!tif) return std::unexpected(tif.error());

    types::OrderStatus order;
    order.order_id = std::to_string(*id);
    // On CANCELED, `c` is the cancel request's ID while `C` carries the
    // original placed order's clientOrderId.
    const std::string orig_cid = OptionalText(ev, "C");
    const std::string cid = OptionalText(ev, "c");
    if (!orig_cid.empty() && orig_cid != "null") {
        order.client_order_id = orig_cid;
    } else if (cid != "null") {
        order.client_order_id = cid;
    }

    if (ev.contains("g") && !ev["g"].is_null()) {
        auto list_id = IntegerMember(ev, "g");
        if (!list_id) {
            return std::unexpected(list_id.error());
        }
        if (*list_id < -1) {
            return std::unexpected(Malformed("invalid \"g\" (orderListId)"));
        }
        if (*list_id >= 0) {
            order.oco_id = std::to_string(*list_id);
        }
    }

    order.symbol = symbol;
    order.side = *side;
    order.type = *type;
    order.time_in_force = *tif;
    order.quantity = *qty;
    order.filled_quantity = *filled;
    order.state = OrderStateFrom(*status_str, *filled);

    if (ev.contains("p") && !ev["p"].is_null()) {
        auto price = DecimalMember(ev, "p");
        if (!price) return std::unexpected(price.error());
        if (price->Sign() < 0) {
            return std::unexpected(Malformed("negative \"p\" (price)"));
        }
        if (price->Sign() > 0) {
            order.limit_price = *price;
        }
    }
    if (ev.contains("P") && !ev["P"].is_null()) {
        auto stop = DecimalMember(ev, "P");
        if (!stop) return std::unexpected(stop.error());
        if (stop->Sign() < 0) {
            return std::unexpected(Malformed("negative \"P\" (stopPrice)"));
        }
        if (stop->Sign() > 0) {
            order.stop_price = *stop;
        }
    }
    if (ev.contains("Z") && !ev["Z"].is_null()) {
        auto quote = DecimalMember(ev, "Z");
        if (!quote) return std::unexpected(quote.error());
        if (filled->Sign() > 0 && quote->Sign() > 0) {
            order.average_fill_price = types::Decimal::Divide(
                *quote, *filled, 8, types::Rounding::kNearest);
        }
    }

    if (auto created = IntegerMember(ev, "O"); created && *created > 0) {
        order.created_time = types::FromEpochMillis(*created);
    }
    if (auto txn = IntegerMember(ev, "T"); txn && *txn > 0) {
        order.updated_time = types::FromEpochMillis(*txn);
    } else if (auto ev_time = IntegerMember(ev, "E"); ev_time && *ev_time > 0) {
        order.updated_time = types::FromEpochMillis(*ev_time);
    } else {
        order.updated_time = order.created_time;
    }

    const std::string reason = OptionalText(ev, "r");
    if (!reason.empty() && reason != "NONE") {
        order.reason = reason;
    }
    return order;
}

}  // namespace

void BinanceUSTradingVenue::HandleExecutionReport(
    const json& ev, types::Timestamp received,
    const ExecutionCallback& callback) {
    const auto emit_catch_up = [&] {
        ExecutionUpdate update;
        update.catch_up = true;
        data::CallGuarded("binanceus ws: execution callback", callback, update);
    };
    auto native = TextMember(ev, "s");
    if (!native || native->empty()) {
        spdlog::warn("binanceus ws: executionReport missing symbol");
        emit_catch_up();
        return;
    }
    for (char& ch : *native) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    auto symbol = data::FromBinanceUSSymbol(*native);
    if (!symbol) {
        spdlog::warn("binanceus ws: {}", symbol.error().message);
        emit_catch_up();
        return;
    }
    if (!mConfiguredSymbols.contains(*symbol)) {
        return;
    }

    auto exec_type = TextMember(ev, "x");
    if (!exec_type || exec_type->empty()) {
        spdlog::warn("binanceus ws: executionReport missing 'x'");
        emit_catch_up();
        return;
    }
    auto order = ParseExecutionReportOrder(ev, *symbol);
    if (!order) {
        spdlog::warn("binanceus ws: malformed executionReport: {}",
                     order.error().message);
        emit_catch_up();
        return;
    }

    std::optional<std::int64_t> event_ms;
    if (auto e = IntegerMember(ev, "E"); e && *e > 0) {
        event_ms = *e;
    } else if (auto t = IntegerMember(ev, "T"); t && *t > 0) {
        event_ms = *t;
    }
    if (event_ms && mLatency && received.time_since_epoch().count() > 0) {
        constexpr std::int64_t kMaxLagMs = 86'400'000;
        const double receipt_ms =
            static_cast<double>(types::ToEpochMillis(received)) +
            static_cast<double>(mApi.ClockOffsetMs());
        const double raw_lag = receipt_ms - static_cast<double>(*event_ms);
        const auto lag_ms = static_cast<std::int64_t>(
            std::clamp(raw_lag, 0.0, static_cast<double>(kMaxLagMs)));
        mLatency->Record("WS binanceus executionReport",
                         std::chrono::milliseconds(lag_ms), true, 200);
    }

    RememberIfAbsent(order->order_id, *symbol);

    // Only x == "TRADE" represents an execution fill (ignore TRADE_PREVENTION,
    // NEW, CANCELED, EXPIRED, etc.).
    if (*exec_type != "TRADE") {
        ExecutionUpdate update;
        update.order = std::move(*order);
        data::CallGuarded("binanceus ws: execution callback", callback, update);
        return;
    }

    auto trade_id = IntegerMember(ev, "t");
    auto last_qty = DecimalMember(ev, "l");
    auto last_price = DecimalMember(ev, "L");
    auto fee = DecimalMember(ev, "n");
    auto maker = Member(ev, "m");
    auto txn_ms = IntegerMember(ev, "T");
    if (!txn_ms) {
        txn_ms = IntegerMember(ev, "E");
    }
    const std::int64_t fill_ms = txn_ms ? *txn_ms : 0;
    const std::string fill_key =
        (trade_id && *trade_id >= 0)
            ? (*native + ":" + std::to_string(*trade_id))
        : trade_id ? (*native + ":bad:" + std::to_string(*trade_id) + ":" +
                      order->order_id + ":" + std::to_string(fill_ms))
                   : (*native + ":bad:missing_t:" + order->order_id + ":" +
                      std::to_string(fill_ms));

    std::string bad;
    if (!trade_id) {
        bad = trade_id.error().message;
    } else if (*trade_id < 0) {
        bad = "invalid trade id " + std::to_string(*trade_id);
    } else if (!last_price) {
        bad = last_price.error().message;
    } else if (last_price->Sign() <= 0) {
        bad = "non-positive price " + last_price->ToString();
    } else if (!last_qty) {
        bad = last_qty.error().message;
    } else if (last_qty->Sign() <= 0) {
        bad = "non-positive qty " + last_qty->ToString();
    } else if (!fee) {
        bad = fee.error().message;
    } else if (fee->Sign() < 0) {
        bad = "negative commission " + fee->ToString();
    } else if (!maker || !maker->is_boolean()) {
        bad = "\"m\" is not a boolean";
    } else if (!txn_ms || *txn_ms < 0) {
        bad = "missing trade time";
    }

    if (!bad.empty()) {
        mBadFills.ReportOnce("binanceus", fill_key, *symbol, bad);
        ExecutionUpdate update;
        update.order = std::move(*order);
        update.catch_up = true;
        data::CallGuarded("binanceus ws: execution callback", callback, update);
        return;
    }

    types::Fill fill;
    fill.fill_id = fill_key;
    fill.order_id = order->order_id;
    fill.client_order_id = order->client_order_id;
    fill.symbol = *symbol;
    fill.side = order->side;
    fill.quantity = *last_qty;
    fill.price = *last_price;
    fill.fee = *fee;
    const std::string fee_asset = OptionalText(ev, "N");
    if (fee_asset != "null") {
        fill.fee_asset = fee_asset;
    }
    fill.liquidity = maker->get<bool>() ? types::Liquidity::kMaker
                                        : types::Liquidity::kTaker;
    fill.time = types::FromEpochMillis(*txn_ms);

    ExecutionUpdate update;
    update.fill = std::move(fill);
    update.order = std::move(*order);
    data::CallGuarded("binanceus ws: execution callback", callback, update);
}

Result<std::unique_ptr<data::Subscription>>
BinanceUSTradingVenue::StreamExecutions(ExecutionCallback callback) {
    if (!callback) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "StreamExecutions: no callback");
    }
    if (mCredentials.api_key.empty() || mCredentials.api_secret.empty()) {
        return MakeError(ErrorCategory::kAuth,
                         "binanceus StreamExecutions: missing API credentials");
    }

    auto core = std::make_shared<ExecutionStreamCore>();
    core->venue = this;
    core->callback = std::move(callback);
    core->retry_initial_delay = mWsRetryInitialDelay;
    const std::weak_ptr<ExecutionStreamCore> weak_core = core;

    data::BinanceUSWsHost::Callbacks ws_cb;
    ws_cb.on_open = [weak_core](bool) {
        auto c = weak_core.lock();
        if (!c) {
            return;
        }
        bool was_live = false;
        std::uint64_t gen = 0;
        {
            std::lock_guard lock(c->mutex);
            if (c->stopped) {
                return;
            }
            gen = ++c->connection_gen;
            c->connected = true;
            if (c->subscribed) {
                c->subscribed = false;
                was_live = true;
            }
            c->retried_clock = false;
            c->pending_sub_id.clear();
            c->subscription_id.reset();
        }
        if (was_live) {
            c->EmitLive(false);
        }
        c->venue->mApi.EnsureClockSynced();

        std::string payload;
        data::BinanceUSWsHost* host_ptr = nullptr;
        {
            std::lock_guard lock(c->mutex);
            if (c->stopped || !c->connected || c->connection_gen != gen) {
                return;
            }
            const std::string id = std::to_string(++c->next_request_id);
            c->pending_sub_id = id;
            payload = c->venue->mApi.WsSubscribeSignatureRequest(id).dump();
            host_ptr = c->host.get();
        }
        if (host_ptr) {
            host_ptr->Send(payload);
        }
    };

    ws_cb.on_close = [weak_core](std::string_view) {
        auto c = weak_core.lock();
        if (!c) {
            return;
        }
        bool was_live = false;
        {
            std::lock_guard lock(c->mutex);
            c->connected = false;
            c->pending_sub_id.clear();
            c->subscription_id.reset();
            if (c->subscribed) {
                c->subscribed = false;
                was_live = !c->stopped;
            }
        }
        if (was_live) {
            c->EmitLive(false);
        }
    };

    ws_cb.on_parse_error = [weak_core](std::string_view) {
        if (auto c = weak_core.lock()) {
            c->EmitCatchUp();
        }
    };

    ws_cb.on_stop = [weak_core]() -> std::string {
        auto c = weak_core.lock();
        if (!c) {
            return {};
        }
        std::lock_guard lock(c->mutex);
        if (!c->subscribed) {
            return {};
        }
        c->subscribed = false;
        const std::string id = std::to_string(++c->next_request_id);
        json params = json::object();
        if (c->subscription_id) {
            params["subscriptionId"] = *c->subscription_id;
        }
        c->subscription_id.reset();
        return json{{"id", id},
                    {"method", "userDataStream.unsubscribe"},
                    {"params", std::move(params)}}
            .dump();
    };

    ws_cb.on_message = [weak_core](const json& msg, types::Timestamp received) {
        auto c = weak_core.lock();
        if (!c) {
            return;
        }
        if (!msg.is_object()) {
            spdlog::warn("binanceus ws: non-object user-data message");
            c->EmitCatchUp();
            return;
        }

        const json* ev = nullptr;
        if (msg.contains("event")) {
            if (!msg["event"].is_object()) {
                spdlog::warn(
                    "binanceus ws: malformed user-data event envelope");
                c->EmitCatchUp();
                return;
            }
            ev = &msg["event"];
        } else if (msg.contains("e")) {
            if (!msg["e"].is_string()) {
                spdlog::warn("binanceus ws: user-data event missing 'e'");
                c->EmitCatchUp();
                return;
            }
            ev = &msg;
        }
        if (ev) {
            const std::string event_type = OptionalText(*ev, "e");
            if (event_type.empty()) {
                spdlog::warn("binanceus ws: user-data event missing 'e'");
                c->EmitCatchUp();
                return;
            }
            if (event_type == "eventStreamTerminated" ||
                event_type == "serverShutdown") {
                if (event_type == "serverShutdown") {
                    spdlog::warn(
                        "binanceus ws: server shutdown notice; reconnecting");
                } else {
                    spdlog::warn(
                        "binanceus ws: user-data stream terminated; "
                        "reconnecting");
                }
                bool was_live = false;
                {
                    std::lock_guard lock(c->mutex);
                    if (c->subscribed) {
                        c->subscribed = false;
                        was_live = !c->stopped;
                    }
                    c->subscription_id.reset();
                    c->pending_sub_id.clear();
                }
                if (was_live) {
                    c->EmitLive(false);
                }
                data::BinanceUSWsHost* host_ptr = nullptr;
                {
                    std::lock_guard lock(c->mutex);
                    if (!c->stopped) {
                        host_ptr = c->host.get();
                    }
                }
                if (host_ptr) {
                    host_ptr->Reconnect();
                }
                return;
            }
            if (event_type == "executionReport") {
                {
                    std::lock_guard lock(c->mutex);
                    if (c->stopped) {
                        return;
                    }
                }
                c->venue->HandleExecutionReport(*ev, received, c->callback);
                return;
            }
            if (event_type == "outboundAccountPosition" ||
                event_type == "balanceUpdate" || event_type == "listStatus" ||
                event_type == "externalLockUpdate") {
                return;
            }
            spdlog::warn("binanceus ws: unhandled user-data event '{}'",
                         event_type);
            c->EmitCatchUp();
            return;
        }

        if (!msg.contains("status") || !msg["status"].is_number_integer()) {
            spdlog::warn("binanceus ws: unrecognized user-data message");
            c->EmitCatchUp();
            return;
        }
        std::string id_str;
        if (msg.contains("id") && msg["id"].is_string()) {
            id_str = msg["id"].get<std::string>();
        } else if (msg.contains("id") && msg["id"].is_number_integer()) {
            id_str = std::to_string(msg["id"].get<std::int64_t>());
        }
        const int status = msg["status"].get<int>();

        std::uint64_t gen = 0;
        std::uint64_t failure_streak = 0;
        bool recovered_after_failure = false;
        bool was_live = false;
        bool retry_clock = false;
        int err_code = 0;
        std::string err_msg = "unknown error";
        {
            std::lock_guard lock(c->mutex);
            if (c->stopped || id_str.empty() || id_str != c->pending_sub_id) {
                return;
            }
            c->pending_sub_id.clear();
            gen = c->connection_gen;
            if (status == 200) {
                c->subscribed = true;
                recovered_after_failure = (c->consecutive_sub_failures > 0);
                c->consecutive_sub_failures = 0;
                c->subscription_id.reset();
                if (msg.contains("result") && msg["result"].is_object()) {
                    const auto& res = msg["result"];
                    if (res.contains("subscriptionId") &&
                        res["subscriptionId"].is_number_integer()) {
                        c->subscription_id =
                            res["subscriptionId"].get<std::int64_t>();
                    }
                }
            } else {
                if (c->subscribed) {
                    c->subscribed = false;
                    was_live = true;
                }
                if (msg.contains("error") && msg["error"].is_object()) {
                    const auto& err = msg["error"];
                    if (err.contains("code") &&
                        err["code"].is_number_integer()) {
                        err_code = err["code"].get<int>();
                    }
                    if (err.contains("msg") && err["msg"].is_string()) {
                        err_msg = err["msg"].get<std::string>();
                    }
                }
                if (err_code == -1021 && !c->retried_clock) {
                    c->retried_clock = true;
                    retry_clock = true;
                } else {
                    failure_streak = ++c->consecutive_sub_failures;
                }
            }
        }

        if (status == 200) {
            if (recovered_after_failure) {
                spdlog::info("binanceus ws: user-data subscription recovered");
            }
            c->EmitLive(true);
            return;
        }
        if (was_live) {
            c->EmitLive(false);
        }

        if (retry_clock) {
            spdlog::warn(
                "binanceus ws: user-data subscribe timestamp refused (-1021); "
                "resyncing clock and retrying");
            auto synced = c->venue->mApi.ResyncClock();
            if (!synced) {
                std::uint64_t streak = 0;
                {
                    std::lock_guard lock(c->mutex);
                    streak = ++c->consecutive_sub_failures;
                }
                const std::string redacted = RedactSecrets(
                    synced.error().ToString(), c->venue->mCredentials);
                if (streak <= 1) {
                    spdlog::error(
                        "binanceus ws: user-data clock resync failed after "
                        "-1021: {}; reconnecting",
                        redacted);
                } else {
                    spdlog::warn(
                        "binanceus ws: user-data clock resync still failing "
                        "(streak {}): {}; reconnecting",
                        streak, redacted);
                }
                c->ScheduleReconnect(gen, streak);
                return;
            }

            std::string retry_payload;
            data::BinanceUSWsHost* host_ptr = nullptr;
            {
                std::lock_guard lock(c->mutex);
                if (c->stopped || !c->connected || c->connection_gen != gen) {
                    return;
                }
                const std::string retry_id =
                    std::to_string(++c->next_request_id);
                c->pending_sub_id = retry_id;
                retry_payload =
                    c->venue->mApi.WsSubscribeSignatureRequest(retry_id).dump();
                host_ptr = c->host.get();
            }
            if (host_ptr) {
                host_ptr->Send(retry_payload);
            }
            return;
        }

        const std::string redacted =
            RedactSecrets(err_msg, c->venue->mCredentials);
        if (failure_streak <= 1) {
            spdlog::error(
                "binanceus ws: user-data subscription failed "
                "(status {}, code {}): {}",
                status, err_code, redacted);
        } else {
            spdlog::warn(
                "binanceus ws: user-data subscription still failing "
                "(streak {}, status {}, code {}): {}",
                failure_streak, status, err_code, redacted);
        }
        const bool auth_error = status == 401 || status == 403 ||
                                err_code == -1022 || err_code == -2014 ||
                                err_code == -2015;
        if (!auth_error) {
            c->ScheduleReconnect(gen, failure_streak);
        }
    };

    auto socket = mMakeSocket ? mMakeSocket() : nullptr;
    core->host = std::make_unique<data::BinanceUSWsHost>(
        mWsApiUrl, std::move(ws_cb),
        data::BinanceUSWsHost::Options{mWsSilenceTimeout, mClock},
        std::move(socket));

    {
        std::lock_guard lock(mStreamsMutex);
        std::erase_if(mStreams,
                      [](const auto& weak) { return weak.expired(); });
        mStreams.push_back(core);
    }

    core->host->Start();
    return std::make_unique<ExecutionSubscription>(std::move(core));
}

}  // namespace kestrel::trading
