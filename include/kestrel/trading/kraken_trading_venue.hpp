#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kestrel/config/credentials.hpp"
#include "kestrel/data/data_source.hpp"
#include "kestrel/data/kraken_quote_stream.hpp"
#include "kestrel/net/http_client.hpp"
#include "kestrel/net/timed_http_client.hpp"
#include "kestrel/trading/order_recovery.hpp"
#include "kestrel/trading/trading_venue.hpp"
#include "kestrel/util/rate_limiter.hpp"
#include "kestrel/util/retry.hpp"

namespace kestrel::trading {

// Computes Kraken's API-Sign header value:
//   base64(HMAC-SHA512(base64decode(secret), uri_path + SHA256(nonce + body)))
// Fails with kAuth when `base64_secret` is empty or not valid base64.
types::Result<std::string> SignKrakenRequest(std::string_view uri_path,
                                             std::string_view nonce,
                                             std::string_view post_data,
                                             std::string_view base64_secret);

// Kraken spot trading over the private REST API (https://api.kraken.com).
//
// Authentication: every private call is a POST to /0/private/<Method>
// (application/x-www-form-urlencoded, or application/json for
// CancelOrderBatch) carrying a strictly increasing `nonce` in the body and
// `API-Key` / `API-Sign` headers. Nonce assignment and HTTP transmission are
// serialized under one lock so concurrent callers in this process (the runner
// thread and the fill poller) never deliver nonces out of order when the API
// key's nonce window is zero; a slow poll can hold up a placement for one round
// trip. Running a second process (`account`, `order`) at the same time needs a
// separate API key or a non-zero nonce window on Kraken.
//
// Orders: PlaceOrder sends /0/private/AddOrder after ApplySymbolRules:
//   market  ordertype=market
//   limit   ordertype=limit, timeinforce=GTC|IOC|FOK, oflags=post when
//           post_only is set (Kraken usually accepts a crossing post-only
//           order with a txid and cancels it at once with reason "Post only
//           order": seen on the next poll, as kRejected; a synchronous
//           EOrder:Post only maps to kWouldTake)
//   stop    ordertype=stop-loss (a stop-market; GTC only, trigger in `price`)
// Every order also carries oflags=fciq, so the fee is taken in the quote
// asset, as fills report it (Kraken's default takes a sell's fee in the base
// asset). Day orders are kUnsupported. Each order carries `cl_ord_id` (the
// caller's, or a generated "kst-<run_id>-<tag4>-<n>" / "kst<tag><n>" ID of at
// most 18 characters). TestOrder sends the same request with `validate=true`,
// so Kraken checks parameters, permissions and funds without placing the order.
//
// PlaceOco is not implemented: Kraken's conditional close attaches one closing
// order to an entry, not a take-profit and stop-loss pair on a held position.
//
// A placement or cancel is never retried. When AddOrder ends with an unknown
// outcome (timeout, network error, 5xx, or an unparseable 2xx), the order is
// looked up by `cl_ord_id` in OpenOrders and ClosedOrders (paging with `ofs`
// across the 5-minute window) before reporting an error.
//
// Only the configured `symbols` ([general] symbols) belong to Kestrel:
// GetOpenOrders, GetFills and CancelAll filter to them (when non-empty),
// leaving orders on other pairs alone. CancelAll sends CancelOrderBatch in
// batches of up to 50 IDs, falling back to CancelOrder one by one for any batch
// that fails.
//
// Rate limits: private account calls draw from `counter_per_second` /
// `counter_burst` (sized for Kraken's Starter tier: max 15, decay 0.33/s;
// OpenOrders, QueryOrders, BalanceEx, TradeVolume and GetWebSocketsToken cost
// 1, TradesHistory and ClosedOrders cost 2). Order placements and cancels cost
// 0 on the account counter and are paced by `orders_per_second` /
// `order_burst`.
//
// Executions: StreamExecutions fetches a private WebSocket token from
// /0/private/GetWebSocketsToken (and a fresh one on every reconnect), connects
// to `ws_auth_url` ("wss://ws-auth.kraken.com/v2"), and subscribes to the v2
// `executions` channel (`snap_orders: true`, `snap_trades: false`). Static
// order fields are cached per `order_id` across each connection so incremental
// `update` deltas yield complete OrderStatus updates, `fill_id` uses `exec_id`
// to match TradesHistory, `live = true` / `false` tracks subscription liveness,
// and `catch_up = true` is emitted whenever a non-ignored event is dropped.
//
// Positions: spot has none, so GetPositions returns an empty list; read
// GetBalances (/0/private/BalanceEx) for what is held.
//
// Fees: GetFees reads the account's fee tier for given pairs from
// /0/private/TradeVolume.
class KrakenTradingVenue : public TradingVenue {
   public:
    // One side's fee on a pair, in percent of the trade's value (0.26 is
    // 0.26%), as Kraken gives it.
    struct FeeRate {
        types::Decimal percent;
        // The next volume tier's fee and the volume that reaches it; empty
        // at the last tier.
        std::optional<types::Decimal> next_percent;
        std::optional<types::Decimal> next_volume;
    };
    struct PairFees {
        types::Symbol symbol;
        FeeRate taker;
        // Empty for a pair that has no maker schedule (takers' fee applies).
        std::optional<FeeRate> maker;
    };
    struct Fees {
        // The account's trading volume that sets its tier (Kraken counts the
        // last 30 days), in `volume_asset`.
        types::Decimal volume;
        std::string volume_asset;
        std::vector<PairFees> pairs;  // sorted by symbol
    };

    using SocketFactory =
        std::function<std::unique_ptr<data::KrakenQuoteSocket>()>;

    struct Options {
        std::string rest_base_url = "https://api.kraken.com";
        std::string ws_auth_url = "wss://ws-auth.kraken.com/v2";
        std::chrono::milliseconds ws_silence_timeout = std::chrono::seconds(60);
        std::chrono::milliseconds ws_failure_backoff = std::chrono::seconds(1);
        SocketFactory make_socket;
        std::shared_ptr<net::LatencyStats> latency;
        util::RetryPolicy retry;
        // Account call counter: Starter tier is max 15, decaying 0.33/s.
        double counter_per_second = 0.3;
        double counter_burst = 12.0;
        // Matching-engine pacing for AddOrder, CancelOrder and
        // CancelOrderBatch.
        double orders_per_second = 1.0;
        double order_burst = 5.0;
        std::function<types::Timestamp()> clock = types::Now;
        util::Sleeper sleeper = util::DefaultSleep;
    };

    using Params = std::vector<std::pair<std::string, std::string>>;

    KrakenTradingVenue(config::KrakenCredentials credentials,
                       std::shared_ptr<data::DataSource> data_source,
                       std::vector<types::Symbol> symbols,
                       std::shared_ptr<net::HttpClient> http, Options options);
    KrakenTradingVenue(config::KrakenCredentials credentials,
                       std::shared_ptr<data::DataSource> data_source,
                       std::vector<types::Symbol> symbols,
                       std::shared_ptr<net::HttpClient> http = nullptr);
    KrakenTradingVenue(config::KrakenCredentials credentials,
                       std::shared_ptr<data::DataSource> data_source);
    ~KrakenTradingVenue() override;

    std::string_view Name() const override { return "kraken"; }

    // Tags generated client order IDs with `run_id` plus a 4-char random
    // process tag ("kst-<run_id>-<tag4>-<seq>", falling back with a warning if
    // it would exceed Kraken's 18-character limit). Ignored if `run_id <= 0`.
    // The fallback also switches ClientOrderIdPrefix() mid-run;
    // OwnsClientOrderId() accepts both forms, so fill ownership still
    // recognizes an order sent before the switch.
    void SetRunId(std::int64_t run_id);
    void SetSymbolRunId(const types::Symbol& symbol, std::int64_t run_id);

    // Sends AddOrder with validate=true: Kraken validates the order without
    // placing it.
    types::Result<void> TestOrder(const types::OrderRequest& request);

    // The account's maker and taker fees on `symbols` (TradeVolume). Fails
    // with kInvalidArgument when `symbols` is empty.
    types::Result<Fees> GetFees(const std::vector<types::Symbol>& symbols);

    using TradingVenue::GetOrder;
    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override;
    types::Result<CancelOutcome> CancelOrder(
        const std::string& order_id) override;
    types::Result<std::vector<std::string>> CancelAll() override;
    types::Result<std::vector<types::OrderStatus>> GetOpenOrders() override;
    types::Result<types::OrderStatus> GetOrder(
        const std::string& order_id) override;
    // Pages /0/private/TradesHistory (`with_cursor=true`, `limit=100`,
    // newest-first) until reaching `since` or the final page. Fails the whole
    // call (never returning a partial page) if a later page fails or the cursor
    // stalls, so callers do not advance their `since` cursor past unread fills.
    types::Result<std::vector<types::Fill>> GetFills(
        types::Timestamp since) override;
    types::Result<std::vector<types::Fill>> GetFillsUntilStopped(
        types::Timestamp since, const std::stop_token& stop) override;
    types::Result<std::vector<types::Fill>> GetFillsForSymbols(
        std::span<const types::Symbol> symbols, types::Timestamp since,
        const std::stop_token& stop = {}) override;
    types::Result<std::vector<types::Position>> GetPositions() override;
    types::Result<std::vector<types::Balance>> GetBalances() override;
    types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
        ExecutionCallback callback) override;
    bool HasSharedAccountFills() const override { return true; }
    std::string ClientOrderIdPrefix() const override;
    bool OwnsClientOrderId(std::string_view client_order_id) const override;
    bool ReportsPendingPlacements() const override { return true; }
    std::optional<PendingPlacement> LastPendingPlacement() const override;
    types::Result<PendingLookupResult> LookupPendingPlacement(
        const PendingPlacement& pending) override;

   private:
    class ExecutionStream;
    class ExecutionSubscription;

    enum class Bucket { kCounter, kOrder };
    struct CallCost {
        Bucket bucket;
        int tokens;
    };
    static constexpr CallCost kBalanceCall{Bucket::kCounter, 1};
    static constexpr CallCost kOpenOrdersCall{Bucket::kCounter, 1};
    static constexpr CallCost kQueryOrdersCall{Bucket::kCounter, 1};
    static constexpr CallCost kClosedOrdersCall{Bucket::kCounter, 2};
    static constexpr CallCost kTradesHistoryCall{Bucket::kCounter, 2};
    static constexpr CallCost kTradeVolumeCall{Bucket::kCounter, 1};
    static constexpr CallCost kWsTokenCall{Bucket::kCounter, 1};
    static constexpr CallCost kOrderCall{Bucket::kOrder, 1};

    types::Result<std::string> GetWebSocketsToken();
    types::Result<nlohmann::json> PostPrivate(const std::string& method,
                                              const Params& params,
                                              CallCost cost, bool idempotent);
    types::Result<nlohmann::json> PostPrivateJson(const std::string& method,
                                                  const nlohmann::json& params,
                                                  CallCost cost,
                                                  bool idempotent);
    types::Result<nlohmann::json> SendOnce(const std::string& method,
                                           const Params& params, CallCost cost);
    types::Result<nlohmann::json> SendSigned(
        const std::string& method, const char* content_type,
        const std::function<std::string(std::uint64_t, const std::string&)>&
            encode_body,
        CallCost cost);

    types::Result<Params> OrderParams(const types::OrderRequest& request,
                                      std::string& client_id,
                                      types::OrderRequest* ruled_out = nullptr);
    std::string_view RunTag() const {
        return std::string_view(mClientTag).substr(0, 4);
    }
    std::string NextClientOrderId(const types::Symbol& norm_symbol = {});
    types::Result<types::OrderStatus> LookupClientOrder(
        const std::string& client_id,
        std::optional<types::Timestamp> not_before,
        std::optional<types::Timestamp> window_start = std::nullopt);
    types::Result<types::OrderStatus> LookupClosedClientOrder(
        const std::string& client_id,
        std::optional<types::Timestamp> not_before,
        std::optional<types::Timestamp> window_start);
    types::Result<types::OrderStatus> LookupClientOrderIn(
        const std::string& method, const char* bucket, const Params& params,
        CallCost cost, const std::string& client_id,
        std::optional<types::Timestamp> not_before);
    types::Result<CancelOutcome> CancelOutcomeOf(const std::string& order_id);
    types::Result<CancelOutcome> ConfirmPendingCancel(
        const std::string& order_id);

    types::Result<types::Symbol> ResolveSymbol(std::string_view native) const;
    // Maps a Kraken pair to a configured symbol: returns the normalized symbol
    // when it is ours, `nullopt` to skip an unconfigured symbol (or an
    // unrecognised pair when `symbols` is non-empty), or `kParse` when the
    // venue is unscoped (`symbols` empty) and the pair cannot be parsed.
    types::Result<std::optional<types::Symbol>> OurSymbol(
        std::string_view native, std::string_view source) const;
    bool IsOurs(const types::Symbol& symbol) const;

    void Remember(const std::string& order_id, const std::string& client_id);
    std::string ClientIdOf(const std::string& order_id);

    types::Result<types::OrderStatus> ParseOrder(
        const std::string& order_id, const nlohmann::json& order,
        std::optional<types::Symbol> known_symbol = std::nullopt);
    types::Result<std::optional<types::Fill>> ParseTrade(
        const std::string& trade_id, const nlohmann::json& trade,
        const types::Symbol& symbol, types::Timestamp time);
    types::Result<std::vector<types::Fill>> FetchFills(
        const std::set<types::Symbol>& symbol_set,
        const std::map<std::string, types::Symbol>& native_symbols,
        types::Timestamp since, const std::stop_token& stop);

    config::KrakenCredentials mCredentials;
    types::Result<std::string> mDecodedSecret;
    std::shared_ptr<data::DataSource> mDataSource;
    std::vector<types::Symbol> mSymbols;
    std::set<types::Symbol> mSymbolSet;
    std::map<std::string, types::Symbol> mNativeSymbols;
    std::shared_ptr<net::HttpClient> mHttp;
    Options mOptions;

    util::RateLimiter mCounterLimiter;
    util::RateLimiter mOrderLimiter;

    std::mutex mSendMutex;
    std::uint64_t mLastNonce = 0;

    std::string mClientTag;
    std::atomic<std::int64_t> mRunId{0};
    std::atomic<bool> mRunIdOverflowed{false};
    std::atomic<bool> mWarnedRunIdFallback{false};
    std::atomic<std::uint64_t> mNextClientId{1};
    mutable std::mutex mRunIdMutex;
    std::map<types::Symbol, std::int64_t> mSymbolRunIds;

    std::mutex mRememberMutex;
    std::map<std::string, std::string> mClientIds;
    std::deque<std::string> mRememberOrder;
    BadFillTracker mBadFills;

    std::mutex mStreamsMutex;
    std::vector<std::weak_ptr<ExecutionStream>> mStreams;
};

}  // namespace kestrel::trading
