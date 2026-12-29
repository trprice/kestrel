#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/config/credentials.hpp"
#include "kestrel/db/database.hpp"
#include "kestrel/trading/paper_trading_venue.hpp"
#include "kestrel/trading/risk_gate.hpp"
#include "kestrel/types/error.hpp"
#include "kestrel/types/symbol.hpp"

namespace kestrel::config {

enum class Mode { kPaper, kLive };
enum class Provider { kSchwab, kKraken, kBinanceUS, kDatabento, kIbkr };

std::string_view ToString(Mode);
std::string_view ToString(Provider);

// Where secrets may come from, injectable so tests don't touch the real
// environment or filesystem.
struct LoadOptions {
    // Returns the value of an environment variable, if set.
    std::function<std::optional<std::string>(const std::string&)> getenv;
    // Directory that relative paths in the config (secrets_file, token_file)
    // resolve against. Defaults to the config file's directory.
    std::filesystem::path base_dir;
    // The config file's name without its extension ("trend-paper"): what
    // alerts call the process unless [alerts] name says otherwise.
    std::string config_name;
};

// The [strategy] table: parameters for whichever strategy --run or --backtest
// names. Values are kept as text; the strategy registry (see factory.hpp)
// parses and validates them.
using StrategyParams = std::map<std::string, std::string>;

// One [[strategies]] slot: its strategy registry name, unique slot label
// (defaulting to `strategy` when omitted), and stringified parameters.
struct StrategySpec {
    std::string strategy;
    std::string label;
    StrategyParams params;
};

// The [recording] table: whether `run` stores its fills and P&L in the
// database (see db::TradeStore). Needs a [database].
struct RecordingOptions {
    bool enabled = false;
    // How often a P&L snapshot is written; zero writes only the last one.
    std::chrono::milliseconds pnl_interval{60'000};
    // Whether the venue's HTTP and order-side latency rollups are stored too
    // (venue_latency and order_latency), in windows of latency_interval.
    bool latency = true;
    std::chrono::milliseconds latency_interval{60'000};
    // How often a recorded live run syncs the account's fills into
    // account_fills (and once more as it ends); zero never does. See
    // RunnerOptions::account_sync.
    std::chrono::milliseconds account_sync_interval{std::chrono::hours(1)};
};

// The [http] table: how the HTTP calls to the venue are watched.
struct HttpOptions {
    // A call taking this long or longer is logged as a warning.
    std::chrono::milliseconds slow_request{2000};
};

// The [alerts] table, and the webhook / ping key from the secrets: `run`
// posts its error lines and start/stop notices to Discord and pings a
// dead-man's-switch heartbeat while its loop is turning (see net::Alerter).
struct AlertSettings {
    bool enabled = true;    // false: configured but muted
    bool lifecycle = true;  // also post when `run` starts and stops
    // What the messages call this process; default the config file's name.
    std::string name;
    // Per-process check slug (e.g. "zec-mm-live"); absent: no heartbeat.
    std::optional<std::string> heartbeat_slug;
    std::chrono::milliseconds heartbeat_interval{120'000};
    std::string heartbeat_base_url = "https://hc-ping.com";
    // Env KESTREL_ALERTS_DISCORD_WEBHOOK_URL /
    // KESTREL_ALERTS_HEARTBEAT_PING_KEY / KESTREL_ALERTS_REPORT_WEBHOOK_URL,
    // or [alerts] discord_webhook_url / heartbeat_ping_key /
    // report_webhook_url in the secrets file.
    std::optional<AlertCredentials> credentials;

    // <heartbeat_base_url>/<heartbeat_ping_key>/<heartbeat_slug> when both
    // heartbeat_slug and heartbeat_ping_key are set.
    std::optional<std::string> HeartbeatUrl() const {
        if (!heartbeat_slug || !credentials ||
            credentials->heartbeat_ping_key.empty()) {
            return std::nullopt;
        }
        return heartbeat_base_url + "/" + credentials->heartbeat_ping_key +
               "/" + *heartbeat_slug;
    }

    // Same URL with the ping key masked, safe for log and CLI output.
    std::optional<std::string> RedactedHeartbeatUrl() const {
        if (!heartbeat_slug || !credentials ||
            credentials->heartbeat_ping_key.empty()) {
            return std::nullopt;
        }
        return heartbeat_base_url + "/<secret>/" + *heartbeat_slug;
    }
};

// Settings shared by every provider.
struct CommonSettings {
    Mode mode = Mode::kPaper;
    std::vector<types::Symbol> symbols;
    trading::PaperOptions paper;
    // [paper] account: the saved account a paper `run` trades; empty for one
    // that lasts as long as the process. Backtests ignore it.
    std::string paper_account;
    std::optional<db::ConnectionOptions> database;  // absent: no [database]
    std::optional<trading::RiskLimits> risk;        // absent: no [risk]
    // [risk.<name>]: per-strategy (or per-slot label) limits that replace the
    // [risk] ones key by key.
    std::map<std::string, trading::RiskLimits> strategy_risk;
    StrategyParams strategy;               // empty: no [strategy]
    std::vector<StrategySpec> strategies;  // empty: no [[strategies]]
    RecordingOptions recording;
    HttpOptions http;
    AlertSettings alerts;
};

// Base class for per-provider configuration, loaded from a TOML file:
//
//   [general]
//   provider = "kraken"          # schwab | kraken | binanceus | databento
//                                # or ibkr
//   mode     = "paper"           # paper | live
//   symbols  = ["BTC/USD"]
//
//   [database]                   # optional; PostgreSQL + TimescaleDB
//   host = "localhost"           # omit for the local socket
//   port = 5432
//   dbname = "kestrel"
//   user = "kestrel"
//   sslmode = "prefer"
//   # password: KESTREL_DATABASE_PASSWORD or [database] password in the
//   # secrets file (or libpq's own PGPASSWORD / ~/.pgpass when unset)
//
//   [paper]                      # optional; see PaperOptions
//   initial_balances = { USD = "10000" }
//   maker_fee_bps = 25
//   taker_fee_bps = 40
//   slippage_bps  = 5
//   limit_fill_model = "cross"   # or "conservative"
//   allow_short = false          # sells past the holding go short
//   short_margin = 1.5           # collateral, times the short's value
//   short_maintenance_margin = 1 # margin call below this multiple
//   short_borrow_bps = 0         # annualized borrow fee on open shorts
//   order_latency_ms  = 0        # orders and cancels reach the book later
//   account = "btc-breakout"     # `run` keeps the account in [database] and
//                                # goes on with it after a restart
//   report_latency_ms = 0        # fills and order states are pushed later
//
//   [risk]                       # optional; see RiskLimits. Required for live
//                                # runs. A [risk] table with no limits is
//                                # treated as absent.
//   max_order_notional    = "1000"
//   max_position_notional = "5000"
//   max_open_orders       = 5
//   max_orders_per_minute = 10
//   max_daily_loss        = "250"
//   allowed_symbols       = ["BTC/USD"]
//   max_price_age_ms      = 5000
//   max_orders_per_day    = 20
//   max_consecutive_losses = 3
//   max_drawdown          = "400"
//
//   [risk.ma_crossover]         # optional per-strategy overrides: each key
//   max_orders_per_day = 6       # given here replaces the [risk] value for
//                                # that strategy only (allowed_symbols
//                                # replaces the whole list)
//
//   [recording]                  # optional; `run` stores its fills and P&L
//   enabled = true               # in the [database] (default false)
//   pnl_interval_ms = 60000      # snapshot period; 0: only the last one
//   latency = true               # store venue/order latency (default true)
//   latency_interval_ms = 60000  # one row per endpoint or metric per window
//   account_sync_interval_ms = 3600000  # live: sync account_fills; 0: never
//
//   [http]                       # optional
//   slow_request_ms = 2000       # warn about calls at least this slow
//
//   [alerts]                     # optional; the webhook is a secret:
//   enabled = true               # [alerts] discord_webhook_url in the
//   lifecycle = true             # secrets file. Post at start and stop too
//   name = "btc-paper"           # default: the config file's name
//
//   [strategy]                   # optional; parameters, meaning depends on
//   symbol = "BTC/USD"           # the strategy named on the command line
//   ...
class Configuration {
   public:
    virtual ~Configuration() = default;

    virtual Provider GetProvider() const = 0;

    const std::vector<types::Symbol>& GetSymbols() const {
        return mCommon.symbols;
    }
    Mode GetMode() const { return mCommon.mode; }
    const std::optional<db::ConnectionOptions>& GetDatabase() const {
        return mCommon.database;
    }
    // The [risk] limits that apply to every strategy.
    const std::optional<trading::RiskLimits>& GetRiskLimits() const {
        return mCommon.risk;
    }
    // [risk.<name>] tables by strategy name (or slot label in [[strategies]]
    // mode).
    const std::map<std::string, trading::RiskLimits>& GetRiskOverrides() const {
        return mCommon.strategy_risk;
    }
    // The limits for one strategy or slot label: [risk] with its overrides
    // laid over it. Absent when neither sets a limit.
    std::optional<trading::RiskLimits> GetRiskLimits(
        const std::string& strategy) const;
    const trading::PaperOptions& GetPaperOptions() const {
        return mCommon.paper;
    }
    const std::string& GetPaperAccount() const { return mCommon.paper_account; }
    const StrategyParams& GetStrategyParams() const { return mCommon.strategy; }
    const std::vector<StrategySpec>& GetStrategies() const {
        return mCommon.strategies;
    }
    bool HasMultiStrategies() const { return !mCommon.strategies.empty(); }
    const RecordingOptions& GetRecording() const { return mCommon.recording; }
    const HttpOptions& GetHttp() const { return mCommon.http; }
    const AlertSettings& GetAlerts() const { return mCommon.alerts; }

   protected:
    explicit Configuration(CommonSettings common)
        : mCommon(std::move(common)) {}

   private:
    CommonSettings mCommon;
};

class KrakenConfiguration : public Configuration {
   public:
    static types::Result<KrakenConfiguration> Load(
        const std::filesystem::path& path);
    static types::Result<KrakenConfiguration> Parse(std::string_view toml_text,
                                                    const LoadOptions& options);

    Provider GetProvider() const override { return Provider::kKraken; }
    const std::string& RestUrl() const { return mRestUrl; }
    const std::string& WsUrl() const { return mWsUrl; }
    const std::string& WsAuthUrl() const { return mWsAuthUrl; }
    // Env: KESTREL_KRAKEN_API_KEY / KESTREL_KRAKEN_API_SECRET, or [kraken] in
    // the secrets file. Empty when not configured; only live mode requires it.
    const std::optional<KrakenCredentials>& Credentials() const {
        return mCredentials;
    }
    // [kraken] live_trading: whether `run` may trade live on Kraken (default
    // true; set false to block live runs).
    bool LiveTrading() const { return mLiveTrading; }

   private:
    KrakenConfiguration(CommonSettings c, std::string rest, std::string ws,
                        std::string ws_auth,
                        std::optional<KrakenCredentials> cr, bool live_trading)
        : Configuration(std::move(c)),
          mRestUrl(std::move(rest)),
          mWsUrl(std::move(ws)),
          mWsAuthUrl(std::move(ws_auth)),
          mCredentials(std::move(cr)),
          mLiveTrading(live_trading) {}
    friend class ConfigParser;
    std::string mRestUrl;
    std::string mWsUrl;
    std::string mWsAuthUrl;
    std::optional<KrakenCredentials> mCredentials;
    bool mLiveTrading = true;
};

class BinanceUSConfiguration : public Configuration {
   public:
    static types::Result<BinanceUSConfiguration> Load(
        const std::filesystem::path& path);
    static types::Result<BinanceUSConfiguration> Parse(
        std::string_view toml_text, const LoadOptions& options);

    Provider GetProvider() const override { return Provider::kBinanceUS; }
    const std::string& RestUrl() const { return mRestUrl; }
    const std::string& WsUrl() const { return mWsUrl; }
    const std::string& WsApiUrl() const { return mWsApiUrl; }
    // Env: KESTREL_BINANCEUS_API_KEY / KESTREL_BINANCEUS_API_SECRET, or
    // [binanceus] in the secrets file.
    const std::optional<BinanceUSCredentials>& Credentials() const {
        return mCredentials;
    }

   private:
    BinanceUSConfiguration(CommonSettings c, std::string rest, std::string ws,
                           std::string ws_api,
                           std::optional<BinanceUSCredentials> cr)
        : Configuration(std::move(c)),
          mRestUrl(std::move(rest)),
          mWsUrl(std::move(ws)),
          mWsApiUrl(std::move(ws_api)),
          mCredentials(std::move(cr)) {}
    friend class ConfigParser;
    std::string mRestUrl;
    std::string mWsUrl;
    std::string mWsApiUrl;
    std::optional<BinanceUSCredentials> mCredentials;
};

class SchwabConfiguration : public Configuration {
   public:
    static types::Result<SchwabConfiguration> Load(
        const std::filesystem::path& path);
    static types::Result<SchwabConfiguration> Parse(std::string_view toml_text,
                                                    const LoadOptions& options);

    Provider GetProvider() const override { return Provider::kSchwab; }
    const std::string& RedirectUri() const { return mRedirectUri; }
    // Where OAuth tokens are persisted (see SchwabTokenStore). Not a secret
    // itself, but the file it names is, so keep it out of version control.
    const std::filesystem::path& TokenFile() const { return mTokenFile; }
    // Env: KESTREL_SCHWAB_APP_KEY / KESTREL_SCHWAB_APP_SECRET, or [schwab] in
    // the secrets file.
    const std::optional<SchwabCredentials>& Credentials() const {
        return mCredentials;
    }
    // [schwab] extended_hours: intraday bars outside the regular session
    // (pre-market, after hours and overnight) too. Default false.
    bool ExtendedHours() const { return mExtendedHours; }
    // [schwab] takeover_reconnect_ms: how long the quote stream waits before
    // reconnecting after another streamer connection for the user (another
    // process, or thinkorswim) took over; reconnecting takes it back. Zero,
    // the default: never reconnect.
    std::chrono::milliseconds TakeoverReconnect() const {
        return mTakeoverReconnect;
    }
    // [schwab] account_number: the account to trade (its number or its
    // hashValue) when the login has more than one. Empty: the first.
    const std::string& AccountNumber() const { return mAccountNumber; }
    // [schwab] live_trading: whether `run` may trade live on Schwab. Default
    // false, until the trading venue has been checked on a real account.
    bool LiveTrading() const { return mLiveTrading; }

   private:
    SchwabConfiguration(CommonSettings c, std::string redirect,
                        std::filesystem::path token_file,
                        std::optional<SchwabCredentials> cr,
                        bool extended_hours,
                        std::chrono::milliseconds takeover_reconnect,
                        std::string account_number, bool live_trading)
        : Configuration(std::move(c)),
          mRedirectUri(std::move(redirect)),
          mTokenFile(std::move(token_file)),
          mCredentials(std::move(cr)),
          mExtendedHours(extended_hours),
          mTakeoverReconnect(takeover_reconnect),
          mAccountNumber(std::move(account_number)),
          mLiveTrading(live_trading) {}
    friend class ConfigParser;
    std::string mRedirectUri;
    std::filesystem::path mTokenFile;
    std::optional<SchwabCredentials> mCredentials;
    bool mExtendedHours = false;
    std::chrono::milliseconds mTakeoverReconnect{0};
    std::string mAccountNumber;
    bool mLiveTrading = false;
};

class DatabentoConfiguration : public Configuration {
   public:
    static types::Result<DatabentoConfiguration> Load(
        const std::filesystem::path& path);
    static types::Result<DatabentoConfiguration> Parse(
        std::string_view toml_text, const LoadOptions& options);

    Provider GetProvider() const override { return Provider::kDatabento; }
    const std::string& RestUrl() const { return mRestUrl; }
    const std::string& Dataset() const { return mDataset; }
    // [databento] venue: database venue key for imported bars, quotes, trades
    // and ledger rows, and what `backtest` reads from. Default "databento".
    const std::string& Venue() const { return mVenue; }
    // [databento] extended_hours: keep intraday bars, quotes and trades in the
    // extended session (07:00 to 09:30 and the close to 20:00 New York time)
    // as well as the regular one. Default false.
    bool ExtendedHours() const { return mExtendedHours; }
    // Env: KESTREL_DATABENTO_API_KEY, or [databento] api_key in the secrets
    // file. Only HTTP pulls need it; `backtest` and `databento --file` do not.
    const std::optional<DatabentoCredentials>& Credentials() const {
        return mCredentials;
    }

   private:
    DatabentoConfiguration(CommonSettings c, std::string rest_url,
                           std::string dataset, std::string venue,
                           bool extended_hours,
                           std::optional<DatabentoCredentials> creds)
        : Configuration(std::move(c)),
          mRestUrl(std::move(rest_url)),
          mDataset(std::move(dataset)),
          mVenue(std::move(venue)),
          mExtendedHours(extended_hours),
          mCredentials(std::move(creds)) {}
    friend class ConfigParser;
    std::string mRestUrl;
    std::string mDataset;
    std::string mVenue;
    bool mExtendedHours = false;
    std::optional<DatabentoCredentials> mCredentials;
};

// Interactive Brokers market data through a running TWS or IB Gateway, for
// futures (see data::IbkrDataSource). Paper mode only for now: Kestrel does
// not yet place orders at IBKR.
//
//   [ibkr]
//   host = "127.0.0.1"
//   port = 4002                    # IB Gateway paper; 4001 live, 7497/7496 TWS
//   client_id = 1                  # one connection per id
//   exchange = "CME"
//   currency = "USD"
//   roll_days_before_expiry = 8
//   extended_hours = false
//   market_data = "live"           # or "delayed" (no subscription needed)
class IbkrConfiguration : public Configuration {
   public:
    static types::Result<IbkrConfiguration> Load(
        const std::filesystem::path& path);
    static types::Result<IbkrConfiguration> Parse(
        std::string_view toml_text, const LoadOptions& options);

    Provider GetProvider() const override { return Provider::kIbkr; }
    const std::string& Host() const { return mHost; }
    int Port() const { return mPort; }
    int ClientId() const { return mClientId; }
    const std::string& Exchange() const { return mExchange; }
    const std::string& Currency() const { return mCurrency; }
    int RollDaysBeforeExpiry() const { return mRollDays; }
    bool ExtendedHours() const { return mExtendedHours; }
    // True for market_data = "delayed".
    bool DelayedData() const { return mDelayedData; }

   private:
    IbkrConfiguration(CommonSettings c, std::string host, int port,
                      int client_id, std::string exchange, std::string currency,
                      int roll_days, bool extended_hours, bool delayed_data)
        : Configuration(std::move(c)),
          mHost(std::move(host)),
          mPort(port),
          mClientId(client_id),
          mExchange(std::move(exchange)),
          mCurrency(std::move(currency)),
          mRollDays(roll_days),
          mExtendedHours(extended_hours),
          mDelayedData(delayed_data) {}
    friend class ConfigParser;
    std::string mHost;
    int mPort = 4002;
    int mClientId = 1;
    std::string mExchange;
    std::string mCurrency;
    int mRollDays = 8;
    bool mExtendedHours = false;
    bool mDelayedData = false;
};

// Every credential `config` holds (the venue's keys, the database password,
// the Schwab account number, the heartbeat ping key, and both Discord
// webhooks with their tokens alone), for net::AlerterOptions::secrets, so
// none can reach Discord even if a log line or an error quotes one.
std::vector<std::string> AlertSecrets(const Configuration& config);

// Reads [general] provider from the file and returns the matching subclass.
types::Result<std::unique_ptr<Configuration>> LoadConfiguration(
    const std::filesystem::path& path);

}  // namespace kestrel::config
