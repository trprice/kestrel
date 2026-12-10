#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/config/credentials.hpp"
#include "kestrel/data/data_source.hpp"
#include "kestrel/net/http_client.hpp"
#include "kestrel/trading/binanceus_api.hpp"
#include "kestrel/trading/order_recovery.hpp"
#include "kestrel/trading/trading_venue.hpp"

namespace kestrel::trading {

// Binance.US spot trading over the signed REST API (see BinanceUSApi for the
// keys, signing, clock and rate-limit handling).
//
// Orders: PlaceOrder sends POST /api/v3/order after ApplySymbolRules (tick,
// lot, minimum size and value, from the data source's symbol info):
//   market  MARKET
//   limit   LIMIT, with timeInForce GTC, IOC or FOK
//   stop    STOP_LOSS (a stop-market; no time in force)
// A DAY order is kUnsupported: Binance.US has no day orders. Every order gets
// a client order ID, the caller's if it set one, otherwise "kst-" plus the
// recorded run's ID (SetRunId) or a per-process random tag, and a counter, so
// the account's orders and fills show which came from Kestrel and which run.
//
// A placement is never sent twice. When it fails in a way that leaves its fate
// unknown (a timeout, a broken connection, a 5xx), the order is looked up by
// its client order ID: found, it is acknowledged as it stands; not found after
// a second look a second later, the original error is returned with the
// client ID in the message, as the order may still turn up (it would then be
// visible in GetOpenOrders but not tracked by the caller). New orders are held
// to Binance's order rate (orders_per_second, order_burst), on top of the
// request weight.
//
// CancelOrder sends DELETE /api/v3/order. Binance answers an order that is no
// longer open with -2011, so the order is then looked up to tell kAlreadyFilled
// from kAlreadyClosed, and kNotFound means the venue does not know it at all.
// A cancel whose fate is unknown is looked up the same way. CancelAll sends
// DELETE /api/v3/openOrders per configured symbol; every symbol is tried even
// if one fails, and the error then names the failures and what was cancelled.
//
// TestOrder sends the same request to POST /api/v3/order/test, which checks
// it (signature, filters, permissions) without placing anything.
//
// Every call that needs a symbol (Binance has no account-wide order or trade
// query that is cheap enough to poll) goes over the `symbols` the venue was
// given, which is [general] symbols. An order or fill on any other symbol is
// invisible to it.
//
// StreamExecutions subscribes to Binance.US's WebSocket API user-data stream
// (`userDataStream.subscribe.signature` on Options::ws_api_url) with the API
// key and HMAC-SHA256 signature, pushing fills and order state transitions for
// `symbols`, reporting stream liveness (`live = true` / `false`), and
// requesting a REST catch-up (`catch_up = true`) if a frame is malformed or a
// trade fill fails validation.
//
// Positions: spot has none, and the venue cannot tell what the account held
// before it started, so GetPositions returns an empty list, as the paper venue
// does for holdings it never bought. Read GetBalances for what is held.
class BinanceUSTradingVenue : public TradingVenue {
   public:
    // `http` defaults to a timed HTTP client; tests pass a fake.
    BinanceUSTradingVenue(config::BinanceUSCredentials credentials,
                          std::shared_ptr<data::DataSource> data_source,
                          std::vector<types::Symbol> symbols,
                          std::shared_ptr<net::HttpClient> http = nullptr,
                          const BinanceUSApi::Options& options = {});
    ~BinanceUSTradingVenue() override;

    std::string_view Name() const override { return "binanceus"; }

    // Tags generated client order IDs with `run_id` plus a 4-char random
    // process tag ("kst-<run_id>-<tag4>-<seq>") instead of the 8-char random
    // tag. Ignored if `run_id <= 0`.
    void SetRunId(std::int64_t run_id);
    void SetSymbolRunId(const types::Symbol& symbol, std::int64_t run_id);

    // Builds and checks `request` exactly as PlaceOrder would and sends it to
    // the test endpoint: nothing is placed. Succeeds if Binance accepts it.
    types::Result<void> TestOrder(const types::OrderRequest& request);

    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override;
    // POST /api/v3/order/oco: a LIMIT_MAKER leg and a STOP_LOSS leg. Like
    // PlaceOrder it is never sent twice: a placement without an answer is
    // looked up by its legs' client order IDs. A pair found with only one leg,
    // or placed with an answer that cannot be read, is cancelled and reported
    // as not placed.
    types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& request) override;
    types::Result<CancelOutcome> CancelOrder(
        const std::string& order_id) override;
    types::Result<std::vector<std::string>> CancelAll() override;
    types::Result<std::vector<types::OrderStatus>> GetOpenOrders() override;
    types::Result<types::OrderStatus> GetOrder(
        const std::string& order_id) override;
    // Looks up `order_id` on `symbol` directly (one GET /api/v3/order, weight
    // 4), even when `symbol` is not in the venue's configured `symbols`.
    types::Result<types::OrderStatus> GetOrder(
        std::string_view symbol, std::string_view order_id) override;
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
    // Remembers which symbol an order is on, since Binance looks orders up by
    // symbol and order ID but the TradingVenue interface passes only the ID.
    void Remember(const std::string& order_id, const types::Symbol& symbol);
    void RememberIfAbsent(const std::string& order_id,
                          const types::Symbol& symbol);
    std::optional<types::Symbol> SymbolOf(const std::string& order_id);

    // The parameters of a new order: symbol rules applied, a client order ID
    // set. Fills in `native` with the Binance symbol and `ruled_out` (when
    // non-null) with the post-rule request.
    types::Result<BinanceUSApi::Params> OrderParams(
        const types::OrderRequest& request, std::string& native,
        std::string& client_id, types::OrderRequest* ruled_out = nullptr);
    std::string_view RunTag() const {
        return std::string_view(mClientTag).substr(0, 4);
    }
    std::string NextClientOrderId(const types::Symbol& norm_symbol = {});
    // GET /api/v3/order by client order ID; kNotFound if Binance has none or
    // the order predates `placed_local` adjusted by `mApi.ClockOffsetMs()`
    // minus clock-skew slack.
    types::Result<types::OrderStatus> LookupClientOrder(
        const std::string& native, const std::string& client_id,
        types::Timestamp placed_local);
    // Cancels an order list by its client ID (DELETE /api/v3/orderList), for a
    // pair placed but not trackable; says what happened, for an error message.
    std::string CancelList(const std::string& native,
                           const std::string& list_id);
    types::Result<CancelOutcome> CancelOrderOnSymbol(
        const types::Symbol& symbol, const std::string& order_id);
    // What became of an order a cancel could not settle.
    types::Result<CancelOutcome> CancelOutcomeOf(
        const types::Symbol& symbol, const std::string& order_id);
    types::Result<std::vector<types::Fill>> FetchFills(
        std::span<const types::Symbol> symbols, types::Timestamp since,
        const std::stop_token& stop);

    struct ExecutionStreamCore;
    class ExecutionSubscription;
    void HandleExecutionReport(const nlohmann::json& ev,
                               types::Timestamp received,
                               const ExecutionCallback& callback);

    config::BinanceUSCredentials mCredentials;
    std::shared_ptr<data::DataSource>
        mDataSource;  // for tick/lot rules via ApplySymbolRules
    std::vector<types::Symbol> mSymbols;
    std::set<types::Symbol> mConfiguredSymbols;
    BinanceUSApi mApi;
    std::string mWsApiUrl;
    std::chrono::milliseconds mWsSilenceTimeout;
    std::chrono::milliseconds mWsRetryInitialDelay;
    std::function<std::unique_ptr<data::BinanceUSSocket>()> mMakeSocket;
    net::LatencyStats* mLatency = nullptr;
    std::function<types::Timestamp()> mClock;
    util::Sleeper mSleep;
    util::RateLimiter mOrderLimiter;
    const std::string mClientTag;  // per process; first 4 chars used on run_id
    std::atomic<std::int64_t> mRunId{0};
    std::atomic<bool> mRunIdOverflowed{false};
    std::atomic<bool> mWarnedRunIdFallback{false};
    std::atomic<std::uint64_t> mNextClientId{1};
    mutable std::mutex mRunIdMutex;
    std::map<types::Symbol, std::int64_t> mSymbolRunIds;

    std::mutex mMutex;
    std::map<std::string, types::Symbol> mOrderSymbols;
    std::deque<std::string> mRememberOrder;  // oldest first, to bound the map
    BadFillTracker mBadFills;

    std::mutex mStreamsMutex;
    std::vector<std::weak_ptr<ExecutionStreamCore>> mStreams;
};

}  // namespace kestrel::trading
