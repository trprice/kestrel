#include "kestrel/factory.hpp"

#include <fcntl.h>
#include <spdlog/spdlog.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <set>
#include <stdexcept>
#include <utility>

#include "kestrel/data/binanceus_data_source.hpp"
#include "kestrel/data/databento_data_source.hpp"
#include "kestrel/data/ibkr_data_source.hpp"
#include "kestrel/data/kraken_data_source.hpp"
#include "kestrel/data/schwab_auth.hpp"
#include "kestrel/data/schwab_data_source.hpp"
#include "kestrel/db/account_fill_store.hpp"
#include "kestrel/db/paper_account_store.hpp"
#include "kestrel/db/strategy_state_store.hpp"
#include "kestrel/db/trade_store.hpp"
#include "kestrel/net/timed_http_client.hpp"
#include "kestrel/strategy/breakout.hpp"
#include "kestrel/strategy/ma_crossover.hpp"
#include "kestrel/strategy/market_maker.hpp"
#include "kestrel/strategy/mean_reversion.hpp"
#include "kestrel/strategy/momentum_rotation.hpp"
#include "kestrel/strategy/noise_breakout.hpp"
#include "kestrel/strategy/squeeze_breakout.hpp"
#include "kestrel/strategy/trend_ensemble.hpp"
#include "kestrel/trading/binanceus_trading_venue.hpp"
#include "kestrel/trading/kraken_trading_venue.hpp"
#include "kestrel/trading/paper_trading_venue.hpp"
#include "kestrel/trading/schwab_trading_venue.hpp"
#include "kestrel/util/hmac.hpp"
#include "kestrel/util/notice.hpp"

namespace kestrel {

using types::ErrorCategory;
using types::MakeError;
using types::Result;

namespace {

using VenuePtr = std::unique_ptr<trading::TradingVenue>;

VenuePtr MakePaper(const config::Configuration& cfg,
                   std::shared_ptr<data::DataSource> ds) {
    // A paper run can last for days: keep its history bounded.
    trading::PaperOptions options = cfg.GetPaperOptions();
    options.max_fills = 100'000;
    options.max_closed_orders = 100'000;
    for (const auto& change : options.fee_changes) {
        std::string symbols;
        for (const auto& symbol : change.symbols) {
            symbols += (symbols.empty() ? "" : ", ") + symbol;
        }
        const types::Decimal bps(10'000, 0);
        spdlog::info("paper fees from {}: maker {} bps, taker {} bps on {}",
                     types::FormatIso8601(change.from),
                     (change.maker_fee_rate * bps).Normalized().ToString(),
                     (change.taker_fee_rate * bps).Normalized().ToString(),
                     symbols.empty() ? "every other symbol" : symbols);
    }
    return std::make_unique<trading::PaperTradingVenue>(std::move(ds), options);
}

types::Error MissingCredentials(std::string_view provider,
                                std::string_view hint) {
    return MakeError(ErrorCategory::kAuth,
                     "live mode on " + std::string(provider) +
                         " needs credentials; set " + std::string(hint) +
                         " or add them to the secrets file")
        .error();
}

Result<Components> BuildKraken(const config::KrakenConfiguration& cfg,
                               std::span<const types::Symbol> active_symbols) {
    auto http = net::MakeTimedHttpClient(cfg.GetHttp().slow_request);
    data::KrakenDataSource::Options options;
    options.rest_base_url = cfg.RestUrl();
    options.ws_url = cfg.WsUrl();
    auto ds = std::make_shared<data::KrakenDataSource>(http, options);
    if (cfg.GetMode() == config::Mode::kPaper) {
        return Components{ds, MakePaper(cfg, ds)};
    }
    if (!cfg.Credentials()) {
        return std::unexpected(MissingCredentials(
            "kraken", "KESTREL_KRAKEN_API_KEY and KESTREL_KRAKEN_API_SECRET"));
    }
    trading::KrakenTradingVenue::Options venue_options;
    venue_options.rest_base_url = cfg.RestUrl();
    venue_options.ws_auth_url = cfg.WsAuthUrl();
    std::vector<types::Symbol> symbols(active_symbols.begin(),
                                       active_symbols.end());
    return Components{ds, std::make_unique<trading::KrakenTradingVenue>(
                              *cfg.Credentials(), ds, std::move(symbols), http,
                              std::move(venue_options))};
}

Result<Components> BuildBinanceUS(
    const config::BinanceUSConfiguration& cfg,
    std::span<const types::Symbol> active_symbols) {
    auto http = net::MakeTimedHttpClient(cfg.GetHttp().slow_request);
    data::BinanceUSDataSource::Options ds_options;
    ds_options.rest_base_url = cfg.RestUrl();
    ds_options.ws_url = cfg.WsUrl();
    auto ds = std::make_shared<data::BinanceUSDataSource>(
        http, std::move(ds_options));
    if (cfg.GetMode() == config::Mode::kPaper) {
        return Components{ds, MakePaper(cfg, ds)};
    }
    if (!cfg.Credentials()) {
        return std::unexpected(MissingCredentials(
            "binanceus",
            "KESTREL_BINANCEUS_API_KEY and KESTREL_BINANCEUS_API_SECRET"));
    }
    trading::BinanceUSApi::Options venue_options;
    venue_options.rest_base_url = cfg.RestUrl();
    venue_options.ws_api_url = cfg.WsApiUrl();
    std::vector<types::Symbol> symbols(active_symbols.begin(),
                                       active_symbols.end());
    return Components{ds, std::make_unique<trading::BinanceUSTradingVenue>(
                              *cfg.Credentials(), ds, std::move(symbols), http,
                              venue_options)};
}

// Schwab's market data needs OAuth tokens even in paper mode, so the data
// source fails to build without the app's credentials and a token file from
// `kestrel_app authorize`. An expired refresh token fails here, loudly, rather
// than at the first request.
Result<std::shared_ptr<data::SchwabAuth>> MakeSchwabAuth(
    const config::SchwabConfiguration& cfg,
    const std::shared_ptr<net::HttpClient>& http) {
    if (!cfg.Credentials()) {
        return MakeError(
            ErrorCategory::kAuth,
            "Schwab needs the app's key and secret, even for market data in "
            "paper mode; set KESTREL_SCHWAB_APP_KEY and "
            "KESTREL_SCHWAB_APP_SECRET or add them to the secrets file");
    }
    auto auth = std::make_shared<data::SchwabAuth>(
        *cfg.Credentials(), config::SchwabTokenStore(cfg.TokenFile()), http,
        cfg.RedirectUri());
    if (auto loaded = auth->Load(); !loaded) {
        return std::unexpected(loaded.error());
    }
    return auth;
}

std::shared_ptr<data::SchwabDataSource> MakeSchwabDataSourceFromAuth(
    const config::SchwabConfiguration& cfg,
    const std::shared_ptr<data::SchwabAuth>& auth,
    const std::shared_ptr<net::HttpClient>& http) {
    data::SchwabDataSource::Options options;
    options.extended_hours = cfg.ExtendedHours();
    options.takeover_reconnect = cfg.TakeoverReconnect();
    return std::make_shared<data::SchwabDataSource>(
        std::make_shared<data::SchwabApi>(auth, http,
                                          data::SchwabApi::Options{}),
        std::move(options));
}

Result<std::shared_ptr<data::SchwabDataSource>> MakeSchwabDataSource(
    const config::SchwabConfiguration& cfg) {
    auto http = net::MakeTimedHttpClient(cfg.GetHttp().slow_request);
    auto auth = MakeSchwabAuth(cfg, http);
    if (!auth) {
        return std::unexpected(auth.error());
    }
    return MakeSchwabDataSourceFromAuth(cfg, *auth, http);
}

Result<Components> BuildSchwab(const config::SchwabConfiguration& cfg,
                               std::span<const types::Symbol> active_symbols) {
    auto http = net::MakeTimedHttpClient(cfg.GetHttp().slow_request);
    auto auth = MakeSchwabAuth(cfg, http);
    if (!auth) {
        return std::unexpected(auth.error());
    }
    auto ds = MakeSchwabDataSourceFromAuth(cfg, *auth, http);
    if (cfg.GetMode() == config::Mode::kPaper) {
        return Components{ds, MakePaper(cfg, ds)};
    }
    trading::SchwabTradingVenue::Options venue_options;
    venue_options.account_number = cfg.AccountNumber();
    venue_options.symbols.assign(active_symbols.begin(), active_symbols.end());
    venue_options.streamer = ds->Streamer();
    auto trader_api = std::make_shared<data::SchwabApi>(
        *auth, http, data::SchwabApi::Options{});
    return Components{ds,
                      std::make_unique<trading::SchwabTradingVenue>(
                          std::move(trader_api), ds, std::move(venue_options))};
}

std::shared_ptr<data::DatabentoDataSource> MakeDatabentoDataSource(
    const config::DatabentoConfiguration& cfg) {
    data::DatabentoDataSource::Options options;
    options.extended_hours = cfg.ExtendedHours();
    options.venue = cfg.Venue();
    return std::make_shared<data::DatabentoDataSource>(std::move(options));
}

Result<Components> BuildDatabento(const config::DatabentoConfiguration& cfg) {
    auto ds = MakeDatabentoDataSource(cfg);
    if (cfg.GetMode() == config::Mode::kPaper) {
        return Components{ds, MakePaper(cfg, ds)};
    }
    return MakeError(ErrorCategory::kNotImplemented,
                     "databento is a historical market-data provider and has "
                     "no live trading venue");
}

std::shared_ptr<data::IbkrDataSource> MakeIbkrDataSource(
    const config::IbkrConfiguration& cfg) {
    data::IbkrDataSource::Options options;
    options.session.host = cfg.Host();
    options.session.port = cfg.Port();
    options.session.client_id = cfg.ClientId();
    options.exchange = cfg.Exchange();
    options.currency = cfg.Currency();
    options.roll_days_before_expiry = cfg.RollDaysBeforeExpiry();
    options.extended_hours = cfg.ExtendedHours();
    options.market_data_type = cfg.DelayedData()
                                   ? data::ibkr::MarketDataType::kDelayed
                                   : data::ibkr::MarketDataType::kLive;
    return std::make_shared<data::IbkrDataSource>(std::move(options));
}

Result<Components> BuildIbkr(const config::IbkrConfiguration& cfg) {
    auto ds = MakeIbkrDataSource(cfg);
    if (cfg.GetMode() == config::Mode::kPaper) {
        return Components{ds, MakePaper(cfg, ds)};
    }
    return MakeError(ErrorCategory::kNotImplemented,
                     "ibkr has market data only so far; live trading through "
                     "IBKR is not implemented");
}

using StrategyPtr = std::unique_ptr<strategy::Strategy>;

// Reads the [strategy] parameters, tracking which were used so that a
// misspelled one is an error rather than silently ignored.
class ParamReader {
   public:
    ParamReader(const config::StrategyParams& params,
                const config::Configuration& cfg,
                bool use_paper_quote_asset = false)
        : mParams(params),
          mCfg(cfg),
          mUsePaperQuoteAsset(use_paper_quote_asset) {}

    Result<std::string> Required(const std::string& key) {
        auto it = mParams.find(key);
        if (it == mParams.end()) {
            return Missing(key);
        }
        mUsed.insert(key);
        return it->second;
    }

    Result<types::Symbol> Symbol() {
        auto text = Required("symbol");
        if (!text) {
            return std::unexpected(text.error());
        }
        auto symbol = types::NormalizeSymbol(*text);
        if (!symbol) {
            return std::unexpected(symbol.error());
        }
        const auto& allowed = mCfg.GetSymbols();
        if (std::find(allowed.begin(), allowed.end(), *symbol) ==
            allowed.end()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[strategy] symbol " + *symbol +
                                 " is not in [general] symbols");
        }
        return *symbol;
    }

    Result<std::vector<types::Symbol>> Symbols() {
        auto it = mParams.find("symbols");
        if (it == mParams.end()) {
            if (mCfg.HasMultiStrategies()) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "[[strategies]] needs 'symbols'");
            }
            return Universe();
        }
        mUsed.insert("symbols");
        std::string_view rest = it->second;
        if (rest.empty()) {
            return Bad("symbols", "a non-empty list of symbols");
        }
        const auto& allowed = mCfg.GetSymbols();
        std::vector<types::Symbol> symbols;
        while (true) {
            const auto comma = rest.find(',');
            const auto item = rest.substr(0, comma);
            if (item.empty()) {
                return Bad("symbols", "a non-empty list of symbols");
            }
            auto sym = types::NormalizeSymbol(item);
            if (!sym) {
                return std::unexpected(sym.error());
            }
            if (std::find(allowed.begin(), allowed.end(), *sym) ==
                allowed.end()) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "[strategy] symbol " + *sym +
                                     " is not in [general] symbols");
            }
            symbols.push_back(*sym);
            if (comma == std::string_view::npos) {
                break;
            }
            rest.remove_prefix(comma + 1);
        }
        return symbols;
    }

    // The [general] symbols, for a strategy that trades them all.
    const std::vector<types::Symbol>& Universe() const {
        return mCfg.GetSymbols();
    }

    std::string DefaultQuoteAsset() const {
        return (mUsePaperQuoteAsset || mCfg.GetMode() == config::Mode::kPaper)
                   ? mCfg.GetPaperOptions().default_quote_asset
                   : "USD";
    }

    Result<types::Decimal> Quantity(const std::string& key,
                                    bool optional = false) {
        if (optional && !mParams.contains(key)) {
            return types::Decimal();
        }
        auto text = Required(key);
        if (!text) {
            return std::unexpected(text.error());
        }
        auto d = types::Decimal::Parse(*text);
        if (!d) {
            return Bad(key, "a decimal number");
        }
        return *d;
    }

    // An optional decimal parameter.
    Result<types::Decimal> Number(const std::string& key,
                                  const types::Decimal& fallback) {
        auto it = mParams.find(key);
        if (it == mParams.end()) {
            return fallback;
        }
        mUsed.insert(key);
        auto d = types::Decimal::Parse(it->second);
        if (!d) {
            return Bad(key, "a decimal number");
        }
        return *d;
    }

    // An optional true / false parameter.
    Result<bool> Flag(const std::string& key, bool fallback) {
        auto it = mParams.find(key);
        if (it == mParams.end()) {
            return fallback;
        }
        mUsed.insert(key);
        if (it->second == "true") return true;
        if (it->second == "false") return false;
        return Bad(key, "true or false");
    }

    // An optional whole number of milliseconds; zero is allowed.
    Result<std::chrono::milliseconds> Millis(
        const std::string& key, std::chrono::milliseconds fallback) {
        auto it = mParams.find(key);
        if (it == mParams.end()) {
            return fallback;
        }
        mUsed.insert(key);
        std::int64_t value = 0;
        const auto& text = it->second;
        const auto [end, ec] =
            std::from_chars(text.data(), text.data() + text.size(), value);
        if (ec != std::errc() || end != text.data() + text.size() ||
            value < 0) {
            return Bad(key, "a whole number of milliseconds");
        }
        return std::chrono::milliseconds(value);
    }

    Result<types::Timeframe> Timeframe(const std::string& key,
                                       types::Timeframe fallback) {
        auto it = mParams.find(key);
        if (it == mParams.end()) {
            return fallback;
        }
        mUsed.insert(key);
        auto tf = types::ParseTimeframe(it->second);
        if (!tf) {
            return Bad(key, "a timeframe such as 1h");
        }
        return *tf;
    }

    // An optional word, one of `allowed`.
    Result<std::string> Word(const std::string& key,
                             const std::string& fallback,
                             std::initializer_list<std::string_view> allowed) {
        auto it = mParams.find(key);
        if (it == mParams.end()) {
            return fallback;
        }
        mUsed.insert(key);
        if (std::find(allowed.begin(), allowed.end(), it->second) ==
            allowed.end()) {
            std::string list;
            for (const auto word : allowed) {
                list +=
                    (list.empty() ? "\"" : ", \"") + std::string(word) + "\"";
            }
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[strategy] " + key + " must be one of " + list);
        }
        return it->second;
    }

    // An optional whole number, zero allowed.
    Result<std::size_t> Whole(const std::string& key, std::size_t fallback) {
        auto it = mParams.find(key);
        if (it == mParams.end()) {
            return fallback;
        }
        mUsed.insert(key);
        std::size_t value = 0;
        const auto& text = it->second;
        const auto [end, ec] =
            std::from_chars(text.data(), text.data() + text.size(), value);
        if (ec != std::errc() || end != text.data() + text.size()) {
            return Bad(key, "a whole number");
        }
        return value;
    }

    Result<std::size_t> Count(const std::string& key, std::size_t fallback) {
        auto it = mParams.find(key);
        if (it == mParams.end()) {
            return fallback;
        }
        mUsed.insert(key);
        std::size_t value = 0;
        const auto& text = it->second;
        const auto [end, ec] =
            std::from_chars(text.data(), text.data() + text.size(), value);
        if (ec != std::errc() || end != text.data() + text.size() ||
            value == 0) {
            return Bad(key, "a positive integer");
        }
        return value;
    }

    // An optional list of positive whole numbers, from a TOML array (or the
    // same written as "5,10,20").
    Result<std::vector<std::size_t>> Counts(
        const std::string& key, const std::vector<std::size_t>& fallback) {
        auto it = mParams.find(key);
        if (it == mParams.end()) {
            return fallback;
        }
        mUsed.insert(key);
        std::vector<std::size_t> values;
        std::string_view rest = it->second;
        while (!rest.empty()) {
            const auto comma = rest.find(',');
            const auto item = rest.substr(0, comma);
            std::size_t value = 0;
            const auto [end, ec] =
                std::from_chars(item.data(), item.data() + item.size(), value);
            if (ec != std::errc() || end != item.data() + item.size() ||
                value == 0) {
                return Bad(key, "an array of positive whole numbers");
            }
            values.push_back(value);
            if (comma == std::string_view::npos) {
                break;
            }
            rest.remove_prefix(comma + 1);
            if (rest.empty()) {
                return Bad(key, "an array of positive whole numbers");
            }
        }
        if (values.empty()) {
            return Bad(key, "an array of positive whole numbers");
        }
        return values;
    }

    Result<void> Finish() const {
        for (const auto& [key, value] : mParams) {
            if (!mUsed.contains(key)) {
                return MakeError(
                    ErrorCategory::kInvalidArgument,
                    "[strategy] has an unknown parameter '" + key + "'");
            }
        }
        return {};
    }

   private:
    static std::unexpected<types::Error> Missing(const std::string& key) {
        return std::unexpected(MakeError(ErrorCategory::kInvalidArgument,
                                         "[strategy] needs '" + key + "'")
                                   .error());
    }
    static std::unexpected<types::Error> Bad(const std::string& key,
                                             const char* wanted) {
        return std::unexpected(
            MakeError(ErrorCategory::kInvalidArgument,
                      "[strategy] " + key + " must be " + wanted)
                .error());
    }

    const config::StrategyParams& mParams;
    const config::Configuration& mCfg;
    bool mUsePaperQuoteAsset = false;
    std::set<std::string> mUsed;
};

// Stores a read parameter, keeping the first error.
template <typename T>
void Take(Result<T> read, T& target, std::optional<types::Error>& error) {
    if (read) {
        target = *read;
    } else if (!error) {
        error = read.error();
    }
}

Result<StrategyPtr> BuildMaCrossover(ParamReader& p) {
    strategy::MaCrossoverParams params;
    std::optional<types::Error> error;
    Take(p.Symbol(), params.symbol, error);
    Take(p.Number("target_vol", params.target_vol), params.target_vol, error);
    Take(p.Count("vol_bars", params.vol_bars), params.vol_bars, error);
    Take(p.Count("days_per_year", params.days_per_year), params.days_per_year,
         error);
    Take(p.Number("allocation", params.allocation), params.allocation, error);
    Take(p.Quantity("quantity", !params.target_vol.IsZero()), params.quantity,
         error);
    Take(p.Timeframe("timeframe", params.timeframe), params.timeframe, error);
    Take(p.Count("fast_period", params.fast_period), params.fast_period, error);
    Take(p.Count("slow_period", params.slow_period), params.slow_period, error);
    std::string average = "sma";
    Take(p.Word("average", average, {"sma", "ema"}), average, error);
    params.average = average == "ema"
                         ? strategy::MaCrossoverParams::Average::kEma
                         : strategy::MaCrossoverParams::Average::kSma;
    params.default_quote_asset = p.DefaultQuoteAsset();
    if (error) {
        return std::unexpected(*error);
    }
    if (auto ok = p.Finish(); !ok) {
        return std::unexpected(ok.error());
    }
    try {
        return StrategyPtr(
            std::make_unique<strategy::MaCrossover>(std::move(params)));
    } catch (const std::invalid_argument& e) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         std::string("[strategy] ") + e.what());
    }
}

// The protection rules: each is off unless its flag is set. Every parameter
// is read (and so checked) whether or not its rule is on.
Result<void> ReadProtection(ParamReader& p,
                            strategy::MarketMakerProtection& r) {
    std::optional<types::Error> error;
    Take(p.Flag("stop_loss", r.stop_loss), r.stop_loss, error);
    Take(p.Number("stop_loss_bps", r.stop_loss_bps), r.stop_loss_bps, error);
    Take(p.Flag("loss_cap", r.loss_cap), r.loss_cap, error);
    Take(p.Number("loss_cap_amount", r.loss_cap_amount), r.loss_cap_amount,
         error);
    Take(p.Flag("drawdown_cap", r.drawdown_cap), r.drawdown_cap, error);
    Take(p.Number("drawdown_cap_amount", r.drawdown_cap_amount),
         r.drawdown_cap_amount, error);
    Take(p.Flag("spike_standdown", r.spike_standdown), r.spike_standdown,
         error);
    Take(p.Number("spike_3m_bps", r.spike_3m_bps), r.spike_3m_bps, error);
    Take(p.Number("spike_5m_bps", r.spike_5m_bps), r.spike_5m_bps, error);
    Take(p.Number("spike_15m_bps", r.spike_15m_bps), r.spike_15m_bps, error);
    Take(p.Millis("spike_pause_ms", r.spike_pause), r.spike_pause, error);
    Take(p.Flag("downtrend_filter", r.downtrend_filter), r.downtrend_filter,
         error);
    Take(p.Number("downtrend_bps", r.downtrend_bps), r.downtrend_bps, error);
    Take(p.Flag("momentum_filter", r.momentum_filter), r.momentum_filter,
         error);
    Take(p.Number("momentum_bps", r.momentum_bps), r.momentum_bps, error);
    Take(p.Flag("cooldown_after_stop", r.cooldown_after_stop),
         r.cooldown_after_stop, error);
    Take(p.Millis("cooldown_ms", r.cooldown), r.cooldown, error);
    Take(p.Flag("reset_state", r.reset_state), r.reset_state, error);
    if (error) {
        return std::unexpected(*error);
    }
    return {};
}

Result<StrategyPtr> BuildMarketMaker(ParamReader& p) {
    strategy::MarketMakerParams params;
    auto symbol = p.Symbol();
    auto quantity = p.Quantity("quantity");
    auto half_spread = p.Quantity("half_spread_bps");
    auto max_inventory = p.Quantity("max_inventory");
    auto vol_multiplier = p.Number("vol_multiplier", params.vol_multiplier);
    auto vol_window = p.Millis("vol_window_ms", params.vol_window);
    auto max_half_spread =
        p.Number("max_half_spread_bps", params.max_half_spread_bps);
    auto microprice = p.Number("microprice_weight", params.microprice_weight);
    auto flow_pull =
        p.Number("flow_pull_imbalance", params.flow_pull_imbalance);
    auto flow_window = p.Millis("flow_window_ms", params.flow_window);
    auto skew = p.Number("skew_bps", params.skew_bps);
    auto skew_power = p.Number("skew_power", params.skew_power);
    auto skew_age = p.Millis("skew_age_ms", params.skew_age);
    auto requote = p.Number("requote_bps", params.requote_bps);
    auto requote_toward =
        p.Number("requote_toward_bps", requote ? *requote : params.requote_bps);
    auto max_age = p.Millis("max_quote_age_ms", params.max_quote_age);
    auto post_only = p.Flag("post_only", params.post_only);
    auto keep_at_touch = p.Flag("keep_at_touch", params.keep_at_touch);
    auto quiet_pull = p.Millis("quiet_pull_ms", params.quiet_pull);
    auto levels = p.Count("levels", params.levels);
    auto level_step = p.Number("level_step_bps", params.level_step_bps);
    std::string touch_word = "compute";
    auto touch = p.Word("touch", touch_word, {"compute", "join", "improve"});
    auto protection = ReadProtection(p, params.protection);
    if (!symbol) return std::unexpected(symbol.error());
    if (!quantity) return std::unexpected(quantity.error());
    if (!half_spread) return std::unexpected(half_spread.error());
    if (!max_inventory) return std::unexpected(max_inventory.error());
    if (!vol_multiplier) return std::unexpected(vol_multiplier.error());
    if (!vol_window) return std::unexpected(vol_window.error());
    if (!max_half_spread) return std::unexpected(max_half_spread.error());
    if (!microprice) return std::unexpected(microprice.error());
    if (!flow_pull) return std::unexpected(flow_pull.error());
    if (!flow_window) return std::unexpected(flow_window.error());
    if (!skew) return std::unexpected(skew.error());
    if (!skew_power) return std::unexpected(skew_power.error());
    if (!skew_age) return std::unexpected(skew_age.error());
    if (!requote) return std::unexpected(requote.error());
    if (!requote_toward) return std::unexpected(requote_toward.error());
    if (!max_age) return std::unexpected(max_age.error());
    if (!post_only) return std::unexpected(post_only.error());
    if (!keep_at_touch) return std::unexpected(keep_at_touch.error());
    if (!quiet_pull) return std::unexpected(quiet_pull.error());
    if (!levels) return std::unexpected(levels.error());
    if (!level_step) return std::unexpected(level_step.error());
    if (!touch) return std::unexpected(touch.error());
    if (!protection) return std::unexpected(protection.error());
    if (auto ok = p.Finish(); !ok) {
        return std::unexpected(ok.error());
    }
    params.symbol = *symbol;
    params.quantity = *quantity;
    params.half_spread_bps = *half_spread;
    params.max_inventory = *max_inventory;
    params.vol_multiplier = *vol_multiplier;
    params.vol_window = *vol_window;
    params.max_half_spread_bps = *max_half_spread;
    params.microprice_weight = *microprice;
    params.flow_pull_imbalance = *flow_pull;
    params.flow_window = *flow_window;
    params.skew_bps = *skew;
    params.skew_power = *skew_power;
    params.skew_age = *skew_age;
    params.requote_bps = *requote;
    params.requote_toward_bps = *requote_toward;
    params.max_quote_age = *max_age;
    params.post_only = *post_only;
    params.keep_at_touch = *keep_at_touch;
    params.quiet_pull = *quiet_pull;
    params.levels = *levels;
    params.level_step_bps = *level_step;
    using Touch = strategy::MarketMakerParams::Touch;
    params.touch = *touch == "join"      ? Touch::kJoin
                   : *touch == "improve" ? Touch::kImprove
                                         : Touch::kCompute;
    try {
        return StrategyPtr(
            std::make_unique<strategy::MarketMaker>(std::move(params)));
    } catch (const std::invalid_argument& e) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         std::string("[strategy] ") + e.what());
    }
}

Result<StrategyPtr> BuildBreakout(ParamReader& p) {
    using Params = strategy::BreakoutParams;
    Params params;
    std::optional<types::Error> error;
    Take(p.Symbol(), params.symbol, error);
    Take(p.Number("target_vol", params.target_vol), params.target_vol, error);
    Take(p.Count("vol_bars", params.vol_bars), params.vol_bars, error);
    Take(p.Count("days_per_year", params.days_per_year), params.days_per_year,
         error);
    Take(p.Quantity("quantity", !params.target_vol.IsZero()), params.quantity,
         error);
    Take(p.Timeframe("timeframe", params.timeframe), params.timeframe, error);
    std::string setup = "nr";
    Take(
        p.Word("setup", setup,
               {"nr", "inside", "range", "rectangle", "pipe",
                "failed_breakdown", "double_bottom", "triple_bottom",
                "opening_range", "inverse_head_shoulders", "ascending_triangle",
                "symmetrical_triangle", "cup_handle", "fvg", "fair_value_gap"}),
        setup, error);
    params.setup =
        setup == "inside"             ? Params::Setup::kInsideBar
        : setup == "range"            ? Params::Setup::kRange
        : setup == "rectangle"        ? Params::Setup::kRectangle
        : setup == "pipe"             ? Params::Setup::kPipeBottom
        : setup == "failed_breakdown" ? Params::Setup::kFailedBreakdown
        : setup == "double_bottom" || setup == "triple_bottom"
            ? Params::Setup::kMultipleBottom
        : setup == "opening_range" ? Params::Setup::kOpeningRange
        : setup == "inverse_head_shoulders"
            ? Params::Setup::kInverseHeadShoulders
        : setup == "ascending_triangle" || setup == "symmetrical_triangle"
            ? Params::Setup::kTriangle
        : setup == "cup_handle" ? Params::Setup::kCupHandle
        : setup == "fvg" || setup == "fair_value_gap"
            ? Params::Setup::kFairValueGap
            : Params::Setup::kNarrowRange;
    params.bottoms = setup == "triple_bottom" ? 3 : 2;
    params.triangle = setup == "symmetrical_triangle"
                          ? strategy::TriangleKind::kSymmetrical
                          : strategy::TriangleKind::kAscending;
    Take(p.Count("nr_bars", params.nr_bars), params.nr_bars, error);
    Take(p.Count("range_bars", params.range_bars), params.range_bars, error);
    Take(p.Number("touch_zone", params.touch_zone), params.touch_zone, error);
    Take(p.Number("min_gap_bps", params.min_gap_bps), params.min_gap_bps,
         error);
    Take(p.Count("min_touches", params.min_touches), params.min_touches, error);
    Take(p.Flag("shortfall", params.shortfall), params.shortfall, error);
    Take(p.Count("decline_bars", params.decline_bars), params.decline_bars,
         error);
    Take(p.Count("reclaim_bars", params.reclaim_bars), params.reclaim_bars,
         error);
    Take(p.Count("swing_bars", params.swing_bars), params.swing_bars, error);
    Take(p.Count("opening_bars", params.opening_bars), params.opening_bars,
         error);
    std::string confirm = "none";
    Take(p.Word("confirm", confirm, {"none", "closes", "percent"}), confirm,
         error);
    params.confirm = confirm == "closes"    ? Params::Confirm::kCloses
                     : confirm == "percent" ? Params::Confirm::kPercent
                                            : Params::Confirm::kNone;
    Take(p.Count("confirm_closes", params.confirm_closes),
         params.confirm_closes, error);
    Take(p.Number("confirm_percent", params.confirm_percent),
         params.confirm_percent, error);
    std::string entry = "stop";
    Take(p.Word("entry", entry, {"stop", "throwback"}), entry, error);
    params.entry =
        entry == "throwback" ? Params::Entry::kThrowback : Params::Entry::kStop;
    Take(p.Count("throwback_bars", params.throwback_bars),
         params.throwback_bars, error);
    Take(p.Number("stop_buffer_bps", params.stop_buffer_bps),
         params.stop_buffer_bps, error);
    Take(p.Number("atr_stop", params.atr_stop), params.atr_stop, error);
    Take(p.Count("atr_bars", params.atr_bars), params.atr_bars, error);
    Take(p.Number("target_multiple", params.target_multiple),
         params.target_multiple, error);
    Take(p.Flag("resting_target", params.resting_target), params.resting_target,
         error);
    std::string direction = "long";
    Take(p.Word("direction", direction, {"long", "short"}), direction, error);
    params.direction = direction == "short" ? Params::Direction::kShort
                                            : Params::Direction::kLong;
    Take(p.Flag("reverse", params.reverse), params.reverse, error);
    Take(p.Count("arm_bars", params.arm_bars), params.arm_bars, error);
    Take(p.Whole("max_hold_bars", params.max_hold_bars), params.max_hold_bars,
         error);
    Take(p.Whole("trend_sma", params.trend_sma), params.trend_sma, error);
    Take(p.Flag("flatten_at_close", params.flatten_at_close),
         params.flatten_at_close, error);
    Take(p.Number("volume_ratio", params.volume_ratio), params.volume_ratio,
         error);
    Take(p.Count("volume_bars", params.volume_bars), params.volume_bars, error);
    Take(p.Number("breakeven_r", params.breakeven_r), params.breakeven_r,
         error);
    Take(p.Whole("trail_bars", params.trail_bars), params.trail_bars, error);
    Take(p.Number("trail_atr", params.trail_atr), params.trail_atr, error);
    Take(p.Number("risk_per_trade", params.risk_per_trade),
         params.risk_per_trade, error);
    Take(p.Number("risk_fraction", params.risk_fraction), params.risk_fraction,
         error);
    Take(p.Number("allocation", params.allocation), params.allocation, error);
    params.default_quote_asset = p.DefaultQuoteAsset();
    if (error) {
        return std::unexpected(*error);
    }
    if (auto ok = p.Finish(); !ok) {
        return std::unexpected(ok.error());
    }
    try {
        return StrategyPtr(
            std::make_unique<strategy::Breakout>(std::move(params)));
    } catch (const std::invalid_argument& e) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         std::string("[strategy] ") + e.what());
    }
}

Result<StrategyPtr> BuildMomentumRotation(ParamReader& p) {
    strategy::MomentumRotationParams params;
    std::optional<types::Error> error;
    Take(p.Symbols(), params.symbols, error);
    Take(p.Timeframe("timeframe", params.timeframe), params.timeframe, error);
    Take(p.Count("lookback_bars", params.lookback_bars), params.lookback_bars,
         error);
    Take(p.Count("rebalance_bars", params.rebalance_bars),
         params.rebalance_bars, error);
    Take(p.Count("top_n", params.top_n), params.top_n, error);
    Take(p.Flag("positive_only", params.positive_only), params.positive_only,
         error);
    Take(p.Number("invest_fraction", params.invest_fraction),
         params.invest_fraction, error);
    Take(p.Flag("adopt_holdings", params.adopt_holdings), params.adopt_holdings,
         error);
    Take(p.Number("allocation", params.allocation), params.allocation, error);
    params.default_quote_asset = p.DefaultQuoteAsset();
    if (error) {
        return std::unexpected(*error);
    }
    if (auto ok = p.Finish(); !ok) {
        return std::unexpected(ok.error());
    }
    try {
        return StrategyPtr(
            std::make_unique<strategy::MomentumRotation>(std::move(params)));
    } catch (const std::invalid_argument& e) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         std::string("[strategy] ") + e.what());
    }
}

Result<StrategyPtr> BuildTrendEnsemble(ParamReader& p) {
    strategy::TrendEnsembleParams params;
    std::optional<types::Error> error;
    Take(p.Symbols(), params.symbols, error);
    Take(p.Timeframe("timeframe", params.timeframe), params.timeframe, error);
    Take(p.Counts("lookbacks", params.lookbacks), params.lookbacks, error);
    Take(p.Count("vol_bars", params.vol_bars), params.vol_bars, error);
    Take(p.Number("target_vol", params.target_vol), params.target_vol, error);
    Take(p.Count("days_per_year", params.days_per_year), params.days_per_year,
         error);
    Take(p.Number("max_weight", params.max_weight), params.max_weight, error);
    Take(p.Number("rebalance_threshold", params.rebalance_threshold),
         params.rebalance_threshold, error);
    Take(p.Number("invest_fraction", params.invest_fraction),
         params.invest_fraction, error);
    Take(p.Flag("adopt_holdings", params.adopt_holdings), params.adopt_holdings,
         error);
    Take(p.Number("allocation", params.allocation), params.allocation, error);
    params.default_quote_asset = p.DefaultQuoteAsset();
    if (error) {
        return std::unexpected(*error);
    }
    if (auto ok = p.Finish(); !ok) {
        return std::unexpected(ok.error());
    }
    try {
        return StrategyPtr(
            std::make_unique<strategy::TrendEnsemble>(std::move(params)));
    } catch (const std::invalid_argument& e) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         std::string("[strategy] ") + e.what());
    }
}

Result<StrategyPtr> BuildMeanReversion(ParamReader& p) {
    strategy::MeanReversionParams params;
    std::optional<types::Error> error;
    Take(p.Symbol(), params.symbol, error);
    Take(p.Number("target_vol", params.target_vol), params.target_vol, error);
    Take(p.Count("vol_bars", params.vol_bars), params.vol_bars, error);
    Take(p.Count("days_per_year", params.days_per_year), params.days_per_year,
         error);
    Take(p.Number("allocation", params.allocation), params.allocation, error);
    Take(p.Quantity("quantity", !params.target_vol.IsZero()), params.quantity,
         error);
    Take(p.Timeframe("timeframe", params.timeframe), params.timeframe, error);
    Take(p.Count("rsi_period", params.rsi_period), params.rsi_period, error);
    Take(p.Number("oversold", params.oversold), params.oversold, error);
    Take(p.Number("overbought", params.overbought), params.overbought, error);
    Take(p.Whole("bollinger_period", params.bollinger_period),
         params.bollinger_period, error);
    Take(p.Number("bollinger_width", params.bollinger_width),
         params.bollinger_width, error);
    Take(p.Whole("exit_sma", params.exit_sma), params.exit_sma, error);
    Take(p.Whole("trend_sma", params.trend_sma), params.trend_sma, error);
    Take(p.Number("atr_stop", params.atr_stop), params.atr_stop, error);
    Take(p.Count("atr_bars", params.atr_bars), params.atr_bars, error);
    Take(p.Whole("max_hold_bars", params.max_hold_bars), params.max_hold_bars,
         error);
    Take(p.Flag("flatten_at_close", params.flatten_at_close),
         params.flatten_at_close, error);
    params.default_quote_asset = p.DefaultQuoteAsset();
    if (error) {
        return std::unexpected(*error);
    }
    if (auto ok = p.Finish(); !ok) {
        return std::unexpected(ok.error());
    }
    try {
        return StrategyPtr(
            std::make_unique<strategy::MeanReversion>(std::move(params)));
    } catch (const std::invalid_argument& e) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         std::string("[strategy] ") + e.what());
    }
}

Result<StrategyPtr> BuildSqueezeBreakout(ParamReader& p) {
    strategy::SqueezeBreakoutParams params;
    std::optional<types::Error> error;
    Take(p.Symbol(), params.symbol, error);
    Take(p.Number("target_vol", params.target_vol), params.target_vol, error);
    Take(p.Count("vol_bars", params.vol_bars), params.vol_bars, error);
    Take(p.Count("days_per_year", params.days_per_year), params.days_per_year,
         error);
    Take(p.Number("allocation", params.allocation), params.allocation, error);
    Take(p.Quantity("quantity", !params.target_vol.IsZero()), params.quantity,
         error);
    Take(p.Timeframe("timeframe", params.timeframe), params.timeframe, error);
    Take(p.Count("bb_period", params.bb_period), params.bb_period, error);
    Take(p.Number("bb_width", params.bb_width), params.bb_width, error);
    Take(p.Count("kc_ema_period", params.kc_ema_period), params.kc_ema_period,
         error);
    Take(p.Count("kc_atr_period", params.kc_atr_period), params.kc_atr_period,
         error);
    Take(p.Number("kc_multiplier", params.kc_multiplier), params.kc_multiplier,
         error);
    Take(p.Count("squeeze_bars", params.squeeze_bars), params.squeeze_bars,
         error);
    Take(p.Whole("trend_sma", params.trend_sma), params.trend_sma, error);
    Take(p.Number("atr_stop", params.atr_stop), params.atr_stop, error);
    Take(p.Whole("max_hold_bars", params.max_hold_bars), params.max_hold_bars,
         error);
    Take(p.Flag("flatten_at_close", params.flatten_at_close),
         params.flatten_at_close, error);
    params.default_quote_asset = p.DefaultQuoteAsset();
    if (error) {
        return std::unexpected(*error);
    }
    if (auto ok = p.Finish(); !ok) {
        return std::unexpected(ok.error());
    }
    try {
        return StrategyPtr(
            std::make_unique<strategy::SqueezeBreakout>(std::move(params)));
    } catch (const std::invalid_argument& e) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         std::string("[strategy] ") + e.what());
    }
}

Result<StrategyPtr> BuildNoiseBreakout(ParamReader& p) {
    strategy::NoiseBreakoutParams params;
    std::optional<types::Error> error;
    Take(p.Symbol(), params.symbol, error);
    Take(p.Timeframe("timeframe", params.timeframe), params.timeframe, error);
    Take(p.Number("risk_per_trade", params.risk_per_trade),
         params.risk_per_trade, error);
    Take(p.Quantity("quantity", !params.risk_per_trade.IsZero()),
         params.quantity, error);
    std::string direction = "both";
    Take(p.Word("direction", direction, {"both", "long", "short"}), direction,
         error);
    params.direction = direction == "long"
                           ? strategy::NoiseBreakoutParams::Direction::kLong
                       : direction == "short"
                           ? strategy::NoiseBreakoutParams::Direction::kShort
                           : strategy::NoiseBreakoutParams::Direction::kBoth;
    Take(p.Count("sma_bars", params.sma_bars), params.sma_bars, error);
    Take(p.Count("breakout_bars", params.breakout_bars), params.breakout_bars,
         error);
    Take(p.Count("er_bars", params.er_bars), params.er_bars, error);
    Take(p.Number("min_er", params.min_er), params.min_er, error);
    Take(p.Count("noise_days", params.noise_days), params.noise_days, error);
    Take(p.Count("atr_bars", params.atr_bars), params.atr_bars, error);
    Take(p.Number("atr_stop", params.atr_stop), params.atr_stop, error);
    Take(p.Number("trail_atr", params.trail_atr), params.trail_atr, error);
    Take(p.Whole("entry_after_open_minutes", params.entry_after_open_minutes),
         params.entry_after_open_minutes, error);
    Take(p.Whole("entry_before_close_minutes",
                 params.entry_before_close_minutes),
         params.entry_before_close_minutes, error);
    Take(p.Whole("exit_before_close_minutes", params.exit_before_close_minutes),
         params.exit_before_close_minutes, error);
    Take(p.Whole("warmup_bars", params.warmup_bars), params.warmup_bars, error);
    if (error) {
        return std::unexpected(*error);
    }
    if (auto ok = p.Finish(); !ok) {
        return std::unexpected(ok.error());
    }
    try {
        return StrategyPtr(
            std::make_unique<strategy::NoiseBreakout>(std::move(params)));
    } catch (const std::invalid_argument& e) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         std::string("[strategy] ") + e.what());
    }
}

struct StrategyEntry {
    const char* name;
    Result<StrategyPtr> (*build)(ParamReader&);
};

constexpr StrategyEntry kStrategies[] = {
    {"ma_crossover", BuildMaCrossover},
    {"market_maker", BuildMarketMaker},
    {"breakout", BuildBreakout},
    {"momentum_rotation", BuildMomentumRotation},
    {"trend_ensemble", BuildTrendEnsemble},
    {"mean_reversion", BuildMeanReversion},
    {"squeeze_breakout", BuildSqueezeBreakout},
    {"noise_breakout", BuildNoiseBreakout},
};

// Why `run` may not trade live with `cfg`, or nothing if it may. Schwab's
// and Kraken's venues are on by default and can be turned off with
// `live_trading = false` in `[schwab]` or `[kraken]`.
std::optional<std::string> NoLiveVenue(const config::Configuration& cfg) {
    switch (cfg.GetProvider()) {
        case config::Provider::kBinanceUS:
            return std::nullopt;
        case config::Provider::kSchwab:
            if (const auto* schwab =
                    dynamic_cast<const config::SchwabConfiguration*>(&cfg);
                schwab && schwab->LiveTrading()) {
                return std::nullopt;
            }
            return "live trading on schwab is disabled ([schwab] "
                   "live_trading = false)";
        case config::Provider::kKraken:
            if (const auto* kraken =
                    dynamic_cast<const config::KrakenConfiguration*>(&cfg);
                kraken && kraken->LiveTrading()) {
                return std::nullopt;
            }
            return "live trading on kraken is disabled ([kraken] "
                   "live_trading = false)";
        case config::Provider::kDatabento:
            return "databento is a historical market-data provider and has no "
                   "live trading venue";
        case config::Provider::kIbkr:
            return "ibkr has market data only so far; live trading through "
                   "IBKR is not implemented";
    }
    return "live trading on " +
           std::string(config::ToString(cfg.GetProvider())) +
           " is not implemented yet";
}

// Fallback poll interval on Schwab when StreamExecutions (ACCT_ACTIVITY) is
// not live: each poll is two requests against the app's 120 a minute, which
// the data source shares (while ACCT_ACTIVITY reports live = true, Runner uses
// its fill_backstop_interval instead). Kraken's Starter tier decays at 0.33
// counter points a second and TradesHistory costs 2, so it is polled every
// 15 s and the risk gate watches every 30 s (~0.27/s combined with OpenOrders
// when an order rests). That leaves little room: an order's risk checks (open
// orders, a fills read, balances) and lookups of closed orders draw on the
// same counter, and when it runs dry the venue's limiter makes the caller
// wait.
constexpr std::chrono::milliseconds kSchwabFillPollInterval =
    trading::kSchwabFillPollInterval;
constexpr std::chrono::milliseconds kKrakenFillPollInterval{15'000};

// The risk gate reads the fills each time it measures the losses at a new
// price (RiskLimits::watch_interval). Live that is a request or two against
// the provider's limit (Binance.US: weight 20 a symbol of the 2400 a minute
// kept to, the read reaching back at most an hour; Schwab: two of 120), so
// not every second as on the paper venue.
constexpr std::chrono::milliseconds kLiveRiskWatchInterval{10'000};
constexpr std::chrono::milliseconds kKrakenLiveRiskWatchInterval{30'000};

}  // namespace

Result<std::shared_ptr<data::SchwabApi>> CreateSchwabApi(
    const config::Configuration& configuration) {
    if (configuration.GetProvider() != config::Provider::kSchwab) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "needs provider = \"schwab\"");
    }
    const auto& cfg =
        dynamic_cast<const config::SchwabConfiguration&>(configuration);
    auto http = net::MakeTimedHttpClient(cfg.GetHttp().slow_request);
    auto auth = MakeSchwabAuth(cfg, http);
    if (!auth) {
        return std::unexpected(auth.error());
    }
    return std::make_shared<data::SchwabApi>(*auth, http,
                                             data::SchwabApi::Options{});
}

Result<std::shared_ptr<data::DataSource>> CreateDataSource(
    const config::Configuration& configuration) {
    switch (configuration.GetProvider()) {
        case config::Provider::kKraken: {
            const auto& cfg =
                dynamic_cast<const config::KrakenConfiguration&>(configuration);
            data::KrakenDataSource::Options options;
            options.rest_base_url = cfg.RestUrl();
            options.ws_url = cfg.WsUrl();
            return std::make_shared<data::KrakenDataSource>(
                net::MakeTimedHttpClient(cfg.GetHttp().slow_request), options);
        }
        case config::Provider::kBinanceUS: {
            const auto& cfg =
                dynamic_cast<const config::BinanceUSConfiguration&>(
                    configuration);
            data::BinanceUSDataSource::Options options;
            options.rest_base_url = cfg.RestUrl();
            options.ws_url = cfg.WsUrl();
            return std::make_shared<data::BinanceUSDataSource>(
                net::MakeTimedHttpClient(cfg.GetHttp().slow_request),
                std::move(options));
        }
        case config::Provider::kSchwab: {
            auto ds = MakeSchwabDataSource(
                dynamic_cast<const config::SchwabConfiguration&>(
                    configuration));
            if (!ds) {
                return std::unexpected(ds.error());
            }
            return std::shared_ptr<data::DataSource>(std::move(*ds));
        }
        case config::Provider::kDatabento:
            return MakeDatabentoDataSource(
                dynamic_cast<const config::DatabentoConfiguration&>(
                    configuration));
        case config::Provider::kIbkr:
            return MakeIbkrDataSource(
                dynamic_cast<const config::IbkrConfiguration&>(configuration));
    }
    return MakeError(ErrorCategory::kInternal, "unknown provider");
}

std::vector<std::string> StrategyNames() {
    std::vector<std::string> names;
    for (const auto& entry : kStrategies) {
        names.emplace_back(entry.name);
    }
    return names;
}

namespace {

Result<StrategyPtr> BuildStrategyWithQuoteMode(
    const std::string& name, const config::Configuration& cfg,
    const config::StrategyParams& params, bool use_paper_quote_asset) {
    for (const auto& entry : kStrategies) {
        if (name == entry.name) {
            ParamReader reader(params, cfg, use_paper_quote_asset);
            return entry.build(reader);
        }
    }
    return MakeError(ErrorCategory::kNotFound,
                     "unknown strategy '" + name + "'");
}

std::unexpected<types::Error> WithContext(types::Error error,
                                          std::string_view context) {
    error.message = std::string(context) + ": " + error.message;
    return std::unexpected(std::move(error));
}

std::string JoinSlotLabels(const ConfiguredSession& session) {
    std::string joined;
    for (const auto& slot : session.slots) {
        joined += (joined.empty() ? "" : ",") + slot.label;
    }
    return joined;
}

}  // namespace

Result<StrategyPtr> CreateStrategy(const std::string& name,
                                   const config::Configuration& cfg,
                                   const config::StrategyParams& params,
                                   bool use_paper_quote_asset) {
    return BuildStrategyWithQuoteMode(name, cfg, params, use_paper_quote_asset);
}

Result<StrategyPtr> CreateStrategy(const std::string& name,
                                   const config::Configuration& cfg,
                                   bool use_paper_quote_asset) {
    return CreateStrategy(name, cfg, cfg.GetStrategyParams(),
                          use_paper_quote_asset);
}

Result<ConfiguredSession> BuildConfiguredSession(
    const config::Configuration& cfg, bool use_paper_quote_asset) {
    const auto& specs = cfg.GetStrategies();
    if (specs.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "config has no [[strategies]] entries");
    }

    std::set<std::string> active_labels;
    for (const auto& spec : specs) {
        const std::string& label =
            !spec.label.empty() ? spec.label : spec.strategy;
        if (label.empty()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[[strategies]] entry has an empty label");
        }
        if (!active_labels.insert(label).second) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "duplicate [[strategies]] label '" + label + "'");
        }
    }

    for (const auto& [name, overrides] : cfg.GetRiskOverrides()) {
        if (!active_labels.contains(name)) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "[risk." + name + "] does not match any [[strategies]] label");
        }
        if (overrides.max_total_notional || overrides.max_symbol_share ||
            overrides.max_daily_loss || overrides.max_drawdown ||
            overrides.max_drawdown_close) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "[risk." + name + "] cannot set account-only portfolio limits");
        }
    }

    const auto& universe = cfg.GetSymbols();
    if (const auto& global_risk = cfg.GetRiskLimits()) {
        for (const auto& raw_allowed : global_risk->allowed_symbols) {
            const auto norm =
                types::NormalizeSymbol(raw_allowed).value_or(raw_allowed);
            if (std::find(universe.begin(), universe.end(), norm) ==
                universe.end()) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "[risk] allowed_symbols symbol '" + norm +
                                     "' is not in [general] symbols");
            }
        }
    }

    const std::string default_quote =
        (use_paper_quote_asset || cfg.GetMode() == config::Mode::kPaper)
            ? cfg.GetPaperOptions().default_quote_asset
            : "USD";

    ConfiguredSession session;
    session.slots.reserve(specs.size());

    std::set<types::Symbol> union_seen;
    std::map<types::Symbol, std::size_t> symbol_owner;
    std::map<std::string, std::size_t> base_owner;
    std::vector<std::set<std::string>> slot_quotes(specs.size());
    std::vector<bool> slot_pct_sizing(specs.size(), false);
    std::map<std::string, std::size_t> quote_slot_counts;

    for (std::size_t i = 0; i < specs.size(); ++i) {
        const auto& spec = specs[i];
        const std::string label =
            !spec.label.empty() ? spec.label : spec.strategy;
        auto built = BuildStrategyWithQuoteMode(spec.strategy, cfg, spec.params,
                                                use_paper_quote_asset);
        if (!built) {
            return WithContext(built.error(), "strategy '" + label + "'");
        }

        ConfiguredStrategySlot slot;
        slot.label = label;
        slot.strategy_name = spec.strategy;
        slot.strategy = std::move(*built);

        const auto needs = slot.strategy->Needs();
        if (needs.symbols.empty()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "strategy '" + label + "' needs no symbols");
        }

        std::set<types::Symbol> slot_seen;
        for (const auto& raw_sym : needs.symbols) {
            auto norm = types::NormalizeSymbol(raw_sym);
            if (!norm) {
                return WithContext(norm.error(), "strategy '" + label + "'");
            }
            if (std::find(universe.begin(), universe.end(), *norm) ==
                universe.end()) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "strategy '" + label + "' symbol " + *norm +
                                     " is not in [general] symbols");
            }
            if (const auto [sit, sinserted] =
                    symbol_owner.try_emplace(*norm, i);
                !sinserted && sit->second != i) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "symbol " + *norm +
                                     " is shared by [[strategies]] slots '" +
                                     session.slots[sit->second].label +
                                     "' and '" + label + "'");
            }
            auto parts = types::SplitSymbol(*norm);
            if (!parts) {
                return WithContext(parts.error(), "strategy '" + label + "'");
            }
            if (const auto [bit, binserted] =
                    base_owner.try_emplace(parts->base, i);
                !binserted && bit->second != i) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "base asset " + parts->base +
                                     " is shared by [[strategies]] slots '" +
                                     session.slots[bit->second].label +
                                     "' and '" + label + "'");
            }
            const std::string quote = parts->quote.value_or(default_quote);
            if (!quote.empty()) {
                slot_quotes[i].insert(quote);
            }
            if (slot_seen.insert(*norm).second) {
                slot.symbols.push_back(*norm);
            }
            if (union_seen.insert(*norm).second) {
                session.symbols.push_back(*norm);
            }
        }
        for (const auto& q : slot_quotes[i]) {
            ++quote_slot_counts[q];
        }

        if (const auto it = spec.params.find("allocation");
            it != spec.params.end()) {
            auto alloc = types::Decimal::Parse(it->second);
            if (!alloc || alloc->IsNegative()) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "strategy '" + label +
                                     "' allocation must be a non-negative "
                                     "decimal");
            }
            slot.allocation = *alloc;
        }

        const auto positive_param = [&](const char* key) {
            const auto it = spec.params.find(key);
            if (it == spec.params.end()) {
                return false;
            }
            const auto val = types::Decimal::Parse(it->second);
            return val && val->Sign() > 0;
        };
        const bool pct_sizing =
            spec.strategy == "trend_ensemble" ||
            spec.strategy == "momentum_rotation" ||
            (spec.strategy == "breakout" && positive_param("risk_fraction")) ||
            ((spec.strategy == "breakout" || spec.strategy == "ma_crossover" ||
              spec.strategy == "mean_reversion" ||
              spec.strategy == "squeeze_breakout") &&
             positive_param("target_vol"));
        slot_pct_sizing[i] = pct_sizing;

        if (const auto r_it = cfg.GetRiskOverrides().find(label);
            r_it != cfg.GetRiskOverrides().end()) {
            slot.risk_overrides = r_it->second;
            for (const auto& raw_allowed :
                 slot.risk_overrides.allowed_symbols) {
                const auto norm =
                    types::NormalizeSymbol(raw_allowed).value_or(raw_allowed);
                if (!slot_seen.contains(norm)) {
                    std::string msg = "[risk.";
                    msg += label;
                    msg += "] allowed_symbols symbol '";
                    msg += norm;
                    msg += "' is not in slot '";
                    msg += label;
                    msg += "' symbols";
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     std::move(msg));
                }
            }
        }

        session.slots.push_back(std::move(slot));
    }

    // One slot's quote asset may not be another's base (ETH/BTC beside
    // BTC/USD): the account's BTC would be one slot's cash and the other's
    // position at once, and neither the reserved-cash overlay nor the
    // holdings checks can tell the two apart.
    for (std::size_t i = 0; i < session.slots.size(); ++i) {
        for (const auto& q : slot_quotes[i]) {
            if (const auto it = base_owner.find(q);
                it != base_owner.end() && it->second != i) {
                return MakeError(
                    ErrorCategory::kInvalidArgument,
                    "[[strategies]] slot '" + session.slots[i].label +
                        "' quotes in " + q + ", which slot '" +
                        session.slots[it->second].label +
                        "' trades as a base asset; run them on separate "
                        "accounts");
            }
        }
    }

    for (std::size_t i = 0; i < session.slots.size(); ++i) {
        if (!slot_pct_sizing[i]) {
            continue;
        }
        for (const auto& q : slot_quotes[i]) {
            if (quote_slot_counts[q] >= 2 &&
                session.slots[i].allocation.Sign() <= 0) {
                return MakeError(
                    ErrorCategory::kInvalidArgument,
                    "strategy '" + session.slots[i].label +
                        "' shares quote asset " + q +
                        " with another slot and requires allocation > 0");
            }
        }
    }

    session.risk = cfg.GetRiskLimits();
    bool any_slot_effective = false;
    for (const auto& slot : session.slots) {
        if (cfg.GetRiskLimits(slot.label).has_value()) {
            any_slot_effective = true;
            break;
        }
    }
    session.has_effective_risk = session.risk.has_value() || any_slot_effective;
    return session;
}

Result<std::optional<trading::RiskLimits>> ResolveRiskLimits(
    const std::string& strategy, const config::Configuration& cfg) {
    // With [[strategies]], [risk.<name>] sections name slot labels (a slot's
    // label defaults to its strategy), and `strategy` is one of them.
    std::vector<std::string> names;
    if (cfg.HasMultiStrategies()) {
        for (const auto& spec : cfg.GetStrategies()) {
            names.push_back(!spec.label.empty() ? spec.label : spec.strategy);
        }
    } else {
        const auto registry = StrategyNames();
        names.assign(registry.begin(), registry.end());
    }
    for (const auto& [name, limits] : cfg.GetRiskOverrides()) {
        if (std::find(names.begin(), names.end(), name) == names.end()) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                cfg.HasMultiStrategies()
                    ? "[risk." + name +
                          "] does not match any [[strategies]] "
                          "label"
                    : "[risk." + name + "] names an unknown strategy");
        }
    }
    return cfg.GetRiskLimits(strategy);
}

std::optional<trading::RiskLimits> ManualOrderLimits(
    const std::optional<trading::RiskLimits>& limits) {
    if (!limits) {
        return std::nullopt;
    }
    trading::RiskLimits manual;
    manual.allowed_symbols = limits->allowed_symbols;
    manual.max_order_notional = limits->max_order_notional;
    manual.max_position_notional = limits->max_position_notional;
    manual.max_open_orders = limits->max_open_orders;
    manual.max_price_age = limits->max_price_age;
    manual.max_total_notional = limits->max_total_notional;
    manual.max_symbol_share = limits->max_symbol_share;
    manual.shorts = limits->shorts;
    manual.default_quote_asset = limits->default_quote_asset;
    if (manual.allowed_symbols.empty() && !manual.max_order_notional &&
        !manual.max_position_notional && !manual.max_open_orders &&
        !manual.max_total_notional && !manual.max_symbol_share) {
        return std::nullopt;
    }
    return manual;
}

Result<void> ValidateForRun(const config::Configuration& cfg,
                            const std::optional<trading::RiskLimits>& limits) {
    if (cfg.GetMode() != config::Mode::kLive) {
        return {};
    }
    if (!limits) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "live mode needs a [risk] section with at least one "
                         "limit");
    }
    if (auto why = NoLiveVenue(cfg)) {
        return MakeError(ErrorCategory::kNotImplemented, std::move(*why));
    }
    return {};
}

Result<void> ValidateForRun(const config::Configuration& cfg,
                            const ConfiguredSession& session) {
    if (cfg.GetMode() != config::Mode::kLive) {
        return {};
    }
    if (!session.has_effective_risk) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "live mode needs a [risk] section with at least one "
                         "limit");
    }
    if (auto why = NoLiveVenue(cfg)) {
        return MakeError(ErrorCategory::kNotImplemented, std::move(*why));
    }
    return {};
}

namespace detail {

Result<std::shared_ptr<trading::TradeLog>> OpenScopedTradeLog(
    const config::Configuration& cfg, const std::string& strategy,
    const std::string& venue, const std::vector<types::Symbol>& symbols) {
    const auto& options = cfg.GetDatabase();
    if (!options) {
        return MakeError(ErrorCategory::kNotFound,
                         "[recording] needs a [database] section");
    }
    auto connected = db::Database::Connect(*options);
    if (!connected) {
        return std::unexpected(connected.error());
    }
    std::shared_ptr<db::Database> database = std::move(*connected);
    if (auto migrated = database->Migrate(); !migrated) {
        return std::unexpected(migrated.error());
    }
    auto store = db::TradeStore::StartRun(
        database, db::RunInfo{strategy, venue,
                              std::string(config::ToString(cfg.GetMode())),
                              types::Now(), symbols});
    if (!store) {
        return std::unexpected(store.error());
    }
    spdlog::info("recording run {} to the database", *(*store)->RunId());
    return std::shared_ptr<trading::TradeLog>(std::move(*store));
}

Result<std::shared_ptr<trading::TradeLog>> OpenAllSymbolsTradeLog(
    const config::Configuration& cfg, const std::string& strategy,
    const std::string& venue) {
    return OpenScopedTradeLog(cfg, strategy, venue, cfg.GetSymbols());
}

}  // namespace detail

Result<std::shared_ptr<strategy::StateStore>> OpenStateStore(
    const config::Configuration& cfg, const std::string& venue) {
    const auto& options = cfg.GetDatabase();
    if (!options) {
        return MakeError(ErrorCategory::kNotFound,
                         "keeping strategy state needs a [database] section");
    }
    auto connected = db::Database::Connect(*options);
    if (!connected) {
        return std::unexpected(connected.error());
    }
    std::shared_ptr<db::Database> database = std::move(*connected);
    if (auto migrated = database->Migrate(); !migrated) {
        return std::unexpected(migrated.error());
    }
    return std::shared_ptr<strategy::StateStore>(
        std::make_shared<db::StrategyStateStore>(
            database,
            venue + "/" + std::string(config::ToString(cfg.GetMode())) + "/"));
}

Result<OpenedPaperAccount> OpenPaperAccount(
    const config::Configuration& cfg, const std::string& venue,
    const std::vector<std::string>& strategies) {
    const auto& options = cfg.GetDatabase();
    if (!options) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "[paper] account needs a [database] section");
    }
    auto connected = db::Database::Connect(*options);
    if (!connected) {
        return std::unexpected(connected.error());
    }
    std::shared_ptr<db::Database> database = std::move(*connected);
    if (auto migrated = database->Migrate(); !migrated) {
        return std::unexpected(migrated.error());
    }
    const auto& paper = cfg.GetPaperOptions();
    auto opened = db::PaperAccountStore::Open(
        *options, cfg.GetPaperAccount(),
        {venue, strategies, paper.initial_balances, paper.default_quote_asset,
         paper.allow_short});
    if (!opened) {
        return std::unexpected(opened.error());
    }
    std::shared_ptr<db::PaperAccountStore> store = std::move(*opened);
    OpenedPaperAccount account;
    account.resumed = store->Resumed();
    // On the connection of its own: the store's holds transactions open.
    account.state = std::make_shared<db::PaperAccountStateStore>(
        std::make_shared<db::StrategyStateStore>(
            std::move(database),
            "account/" + std::to_string(store->AccountId()) + "/"),
        store);
    account.link_run = [store](std::int64_t run_id) { store->LinkRun(run_id); };
    account.store = std::move(store);
    return account;
}

Result<strategy::RunnerOptions::StartingFillsLoader> OpenAccountFills(
    const config::Configuration& cfg, const std::string& /*venue*/) {
    const auto& options = cfg.GetDatabase();
    if (!options) {
        return MakeError(ErrorCategory::kNotFound,
                         "reading account_fills needs a [database] section");
    }
    auto connected = db::Database::Connect(*options);
    if (!connected) {
        return std::unexpected(connected.error());
    }
    std::shared_ptr<db::Database> database = std::move(*connected);
    if (auto migrated = database->Migrate(); !migrated) {
        return std::unexpected(migrated.error());
    }
    std::vector<std::string> bases;
    std::set<std::string> seen_bases;
    for (const auto& raw : cfg.GetSymbols()) {
        const types::Symbol sym = types::NormalizeSymbol(raw).value_or(raw);
        if (const auto parts = types::SplitSymbol(sym)) {
            if (seen_bases.insert(parts->base).second) {
                bases.push_back(parts->base);
            }
        }
    }
    auto store = std::make_shared<db::AccountFillStore>(std::move(database));
    return strategy::RunnerOptions::StartingFillsLoader(
        [store = std::move(store), symbols = cfg.GetSymbols(),
         bases = std::move(bases)](trading::TradingVenue& venue,
                                   const strategy::RunnerOptions::Clock& clock)
            -> Result<strategy::RunnerOptions::StartingFills> {
            return db::SyncAndLoadStartingFills(venue, *store, symbols, bases,
                                                clock);
        });
}

Result<strategy::RunnerOptions::AccountSync> OpenAccountSync(
    const config::Configuration& cfg,
    const std::shared_ptr<trading::TradingVenue>& venue) {
    const auto& options = cfg.GetDatabase();
    if (!options) {
        return MakeError(ErrorCategory::kNotFound,
                         "syncing account_fills needs a [database] section");
    }
    auto connected = db::Database::Connect(*options);
    if (!connected) {
        return std::unexpected(connected.error());
    }
    std::shared_ptr<db::Database> database = std::move(*connected);
    if (auto migrated = database->Migrate(); !migrated) {
        return std::unexpected(migrated.error());
    }
    auto store = std::make_shared<db::AccountFillStore>(std::move(database));
    return strategy::RunnerOptions::AccountSync(
        [store = std::move(store),
         weak_venue = std::weak_ptr<trading::TradingVenue>(venue),
         symbols = cfg.GetSymbols()](
            const std::stop_token& stop) -> Result<types::FillSync> {
            const auto locked = weak_venue.lock();
            if (!locked) {
                return MakeError(ErrorCategory::kInternal,
                                 "the run's venue is gone");
            }
            return db::SyncAccountFills(
                *locked, *store, symbols,
                types::Now() - std::chrono::days(db::kFirstSyncDays),
                types::Now, stop);
        });
}

namespace {

// A strategy of a run, as [paper] account needs to know it.
struct AccountUser {
    std::string label;
    const strategy::Strategy* strategy = nullptr;
};

// [paper] account: opens the account and hands it to the paper venue. An
// account with no store when the run has none ([paper] account unset, or a
// live run).
Result<OpenedPaperAccount> TakeUpPaperAccount(
    const config::Configuration& cfg, const Components& components,
    const std::vector<AccountUser>& users,
    const PaperAccountFactory& make_account, strategy::RunnerOptions& options) {
    const std::string& name = cfg.GetPaperAccount();
    if (name.empty() || cfg.GetMode() != config::Mode::kPaper) {
        return OpenedPaperAccount{};
    }
    auto* paper =
        dynamic_cast<trading::PaperTradingVenue*>(components.venue.get());
    if (!paper) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "[paper] account needs the paper venue");
    }
    std::vector<std::string> labels;
    std::set<types::Symbol> traded;
    for (const auto& user : users) {
        if (!user.strategy->ContinuesAccount()) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "[paper] account: " + std::string(user.strategy->Name()) +
                    " cannot go on with a trade after a restart");
        }
        // Another strategy under the same label is another strategy.
        const std::string kind(user.strategy->Name());
        labels.push_back(user.label == kind ? kind : user.label + "=" + kind);
        for (const auto& symbol : user.strategy->Needs().symbols) {
            traded.insert(types::NormalizeSymbol(symbol).value_or(symbol));
        }
    }
    // Coins it began with came by no fill: with no cost, neither the positions
    // nor the limits could take them up again.
    const auto& balances = cfg.GetPaperOptions().initial_balances;
    for (const auto& symbol : traded) {
        const auto parts = types::SplitSymbol(symbol);
        const auto held = parts ? balances.find(parts->base) : balances.end();
        if (held != balances.end() && !held->second.IsZero()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[paper] account starts from cash: "
                             "initial_balances holds " +
                                 held->first + ", which this run trades");
        }
    }
    auto account =
        make_account(cfg, std::string(components.data_source->Name()), labels);
    if (!account) {
        return std::unexpected(account.error());
    }
    if (account->resumed) {
        for (const auto& position : account->resumed->positions) {
            if (!position.quantity.IsZero() &&
                !traded.contains(position.symbol)) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "paper account '" + name + "' holds " +
                                     position.symbol +
                                     ", which this run does not trade");
            }
        }
    }
    if (auto used = paper->UseAccount(
            account->store, account->resumed ? &*account->resumed : nullptr);
        !used) {
        return std::unexpected(used.error());
    }
    options.account_state = account->state;
    options.state_store = account->state;
    options.account_resumed = account->resumed.has_value();
    if (account->resumed) {
        std::string held;
        for (const auto& position : account->resumed->positions) {
            if (!position.quantity.IsZero()) {
                held +=
                    (held.empty() ? ", holding " : " and ") + position.symbol;
            }
        }
        util::Notice("paper account '" + name + "' resumed" +
                     (held.empty() ? ", flat" : held));
    } else {
        spdlog::info(
            "paper account '{}' opened: starting from the initial "
            "balances",
            name);
    }
    return account;
}

using SlotTradeLogFactory =
    std::function<Result<std::shared_ptr<trading::TradeLog>>(
        const config::Configuration&, const std::string& label,
        const std::string& venue, const std::vector<types::Symbol>& symbols)>;

Result<std::unique_ptr<strategy::Runner>> BuildMultiSlotRunner(
    const config::Configuration& cfg, ConfiguredSession session,
    const ComponentsFactory& make_components,
    const SlotTradeLogFactory& make_slot_log,
    const StateStoreFactory& make_state,
    const AccountFillsFactory& make_account_fills,
    const AccountSyncFactory& make_account_sync,
    const PaperAccountFactory& make_account) {
    if (session.slots.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "config has no [[strategies]] entries");
    }
    for (const auto& slot : session.slots) {
        if (!slot.strategy) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "strategy '" + slot.label + "': null strategy");
        }
    }
    if (auto ok = ValidateForRun(cfg, session); !ok) {
        return std::unexpected(ok.error());
    }

    const bool default_components =
        make_components.target<detail::CreateComponentsFn>() != nullptr;
    auto components = default_components
                          ? CreateComponents(cfg, session.symbols)
                          : make_components(cfg);
    if (!components) {
        return WithContext(components.error(), "startup");
    }

    strategy::RunnerOptions options;
    options.default_quote_asset =
        cfg.GetMode() == config::Mode::kPaper
            ? cfg.GetPaperOptions().default_quote_asset
            : "USD";
    if (session.has_effective_risk) {
        options.risk = session.risk.value_or(trading::RiskLimits{});
        if (cfg.GetMode() == config::Mode::kPaper) {
            options.risk->shorts = cfg.GetPaperOptions().allow_short;
            options.risk->default_quote_asset =
                cfg.GetPaperOptions().default_quote_asset;
        } else {
            options.risk->watch_interval =
                cfg.GetProvider() == config::Provider::kKraken
                    ? kKrakenLiveRiskWatchInterval
                    : kLiveRiskWatchInterval;
        }
    }
    options.cancel_entries_on_stop = true;
    if (cfg.GetMode() == config::Mode::kLive) {
        if (cfg.GetProvider() == config::Provider::kSchwab) {
            options.fill_poll_interval = kSchwabFillPollInterval;
        } else if (cfg.GetProvider() == config::Provider::kKraken) {
            options.fill_poll_interval = kKrakenFillPollInterval;
        }
    }

    std::vector<AccountUser> users;
    users.reserve(session.slots.size());
    for (const auto& slot : session.slots) {
        users.push_back({slot.label, slot.strategy.get()});
    }
    auto account =
        TakeUpPaperAccount(cfg, *components, users, make_account, options);
    if (!account) {
        return WithContext(account.error(), "paper account");
    }

    std::vector<std::shared_ptr<trading::TradeLog>> slot_logs(
        session.slots.size());
    bool any_trade_log = false;
    if (cfg.GetRecording().enabled) {
        const std::string run_venue(cfg.GetMode() == config::Mode::kPaper
                                        ? components->data_source->Name()
                                        : components->venue->Name());
        auto* binance = dynamic_cast<trading::BinanceUSTradingVenue*>(
            components->venue.get());
        auto* kraken =
            dynamic_cast<trading::KrakenTradingVenue*>(components->venue.get());
        auto* paper =
            dynamic_cast<trading::PaperTradingVenue*>(components->venue.get());

        for (std::size_t i = 0; i < session.slots.size(); ++i) {
            const auto& slot = session.slots[i];
            auto log = make_slot_log(cfg, slot.label, run_venue, slot.symbols);
            if (!log) {
                return WithContext(log.error(), "recording");
            }
            slot_logs[i] = *log;
            if (slot_logs[i]) {
                any_trade_log = true;
                if (const auto run_id = slot_logs[i]->RunId()) {
                    if (account->link_run) {
                        account->link_run(*run_id);
                    }
                    for (const auto& sym : slot.symbols) {
                        if (binance) {
                            binance->SetSymbolRunId(sym, *run_id);
                        } else if (kraken) {
                            kraken->SetSymbolRunId(sym, *run_id);
                        } else if (paper) {
                            paper->SetSymbolRunId(sym, *run_id);
                        }
                    }
                }
            }
        }
        options.pnl_interval = cfg.GetRecording().pnl_interval;
        if (cfg.GetRecording().latency) {
            options.latency_interval = cfg.GetRecording().latency_interval;
        }
    }

    std::vector<std::string> stateful_labels;
    bool any_may_adopt = false;
    for (const auto& slot : session.slots) {
        if (slot.strategy->Needs().state) {
            stateful_labels.push_back(slot.label);
        }
        if (slot.strategy->MayAdopt()) {
            any_may_adopt = true;
        }
    }
    if (!stateful_labels.empty() && !options.state_store) {
        auto store =
            make_state(cfg, std::string(components->data_source->Name()));
        if (store) {
            options.state_store = *store;
        } else if (cfg.GetMode() == config::Mode::kLive ||
                   store.error().category != ErrorCategory::kNotFound) {
            return WithContext(store.error(), "strategy state");
        } else {
            std::string joined;
            for (const auto& l : stateful_labels) {
                joined += (joined.empty() ? "" : ",") + l;
            }
            spdlog::warn("strategy state: {}; {} keeps none across restarts",
                         store.error().ToString(), joined);
        }
    }

    const bool gate_basis = !any_trade_log && session.has_effective_risk &&
                            any_may_adopt && cfg.GetDatabase().has_value();
    if ((any_trade_log || gate_basis) && cfg.GetMode() == config::Mode::kLive &&
        cfg.GetProvider() != config::Provider::kSchwab &&
        components->venue->Name() != "paper") {
        options.account_symbols = cfg.GetSymbols();
        auto fills =
            make_account_fills(cfg, std::string(components->venue->Name()));
        if (fills) {
            options.starting_fills = std::move(*fills);
        } else if (gate_basis) {
            spdlog::warn(
                "account fills: {}; the risk gate counts what the strategies "
                "adopt at start at the startup price",
                fills.error().ToString());
        } else if (fills.error().category == ErrorCategory::kNotFound) {
            options.starting_fills =
                [](trading::TradingVenue&,
                   const strategy::RunnerOptions::Clock& clock) {
                    return Result<strategy::RunnerOptions::StartingFills>(
                        strategy::RunnerOptions::StartingFills{clock(), {}});
                };
        } else {
            return WithContext(fills.error(), "account fills");
        }
    }

    std::shared_ptr<trading::TradingVenue> venue(std::move(components->venue));
    if (any_trade_log && cfg.GetMode() == config::Mode::kLive &&
        venue->HasSharedAccountFills() &&
        cfg.GetRecording().account_sync_interval >
            std::chrono::milliseconds::zero()) {
        auto sync = make_account_sync(cfg, venue);
        if (sync) {
            options.account_sync = std::move(*sync);
            options.account_sync_interval =
                cfg.GetRecording().account_sync_interval;
        } else if (sync.error().category != ErrorCategory::kNotFound) {
            return WithContext(sync.error(), "account sync");
        }
    }

    std::vector<strategy::RunnerSlot> runner_slots;
    runner_slots.reserve(session.slots.size());
    for (std::size_t i = 0; i < session.slots.size(); ++i) {
        auto& slot = session.slots[i];
        runner_slots.push_back(strategy::RunnerSlot{
            std::move(slot.label), std::move(slot.strategy),
            std::move(slot.risk_overrides), std::move(slot_logs[i])});
    }

    auto runner = std::make_unique<strategy::Runner>(
        components->data_source, std::move(venue), std::move(runner_slots),
        std::move(options));
    if (const auto gate = runner->RiskGate()) {
        if (auto baseline = gate->ResetDailyBaseline(); !baseline) {
            return WithContext(baseline.error(),
                               "cannot start the daily loss count");
        }
    }
    return runner;
}

}  // namespace

Result<std::unique_ptr<strategy::Runner>> CreateRunner(
    const config::Configuration& cfg) {
    auto session = BuildConfiguredSession(cfg);
    if (!session) {
        return std::unexpected(session.error());
    }
    if (auto ok = ValidateForRun(cfg, *session); !ok) {
        return std::unexpected(ok.error());
    }
    return CreateRunner(cfg, std::move(*session));
}

Result<std::unique_ptr<strategy::Runner>> CreateRunner(
    const config::Configuration& cfg, ConfiguredSession session) {
    return BuildMultiSlotRunner(
        cfg, std::move(session), CreateComponents,
        [](const config::Configuration& c, const std::string& label,
           const std::string& venue, const std::vector<types::Symbol>& syms) {
            return OpenTradeLog(c, label, venue, syms);
        },
        OpenStateStore, OpenAccountFills, OpenAccountSync, OpenPaperAccount);
}

Result<std::unique_ptr<strategy::Runner>> CreateRunner(
    const config::Configuration& cfg, const ComponentsFactory& make_components,
    const TradeLogFactory& make_log, const StateStoreFactory& make_state,
    const AccountFillsFactory& make_account_fills,
    const AccountSyncFactory& make_account_sync,
    const PaperAccountFactory& make_account) {
    auto session = BuildConfiguredSession(cfg);
    if (!session) {
        return std::unexpected(session.error());
    }
    if (auto ok = ValidateForRun(cfg, *session); !ok) {
        return std::unexpected(ok.error());
    }
    const bool default_log =
        make_log.target<detail::OpenTradeLogFn>() != nullptr;
    SlotTradeLogFactory slot_log =
        [&make_log, default_log](
            const config::Configuration& c, const std::string& label,
            const std::string& venue, const std::vector<types::Symbol>& syms) {
            return default_log ? OpenTradeLog(c, label, venue, syms)
                               : make_log(c, label, venue);
        };
    return BuildMultiSlotRunner(cfg, std::move(*session), make_components,
                                slot_log, make_state, make_account_fills,
                                make_account_sync, make_account);
}

Result<std::unique_ptr<strategy::Runner>> CreateRunner(
    const std::string& strategy_name, const config::Configuration& cfg,
    const ComponentsFactory& make_components, const TradeLogFactory& make_log,
    const StateStoreFactory& make_state,
    const AccountFillsFactory& make_account_fills,
    const AccountSyncFactory& make_account_sync,
    const PaperAccountFactory& make_account) {
    if (cfg.HasMultiStrategies()) {
        if (!strategy_name.empty()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "cannot specify strategy '" + strategy_name +
                                 "' when [[strategies]] is configured");
        }
        return CreateRunner(cfg, make_components, make_log, make_state,
                            make_account_fills, make_account_sync,
                            make_account);
    }
    auto limits = ResolveRiskLimits(strategy_name, cfg);
    if (!limits) {
        return WithContext(limits.error(), "risk");
    }
    if (auto ok = ValidateForRun(cfg, *limits); !ok) {
        return std::unexpected(ok.error());
    }
    auto strategy = CreateStrategy(strategy_name, cfg);
    if (!strategy) {
        return WithContext(strategy.error(), "strategy");
    }
    return CreateRunner(strategy_name, cfg, std::move(*strategy), *limits,
                        make_components, make_log, make_state,
                        make_account_fills, make_account_sync, make_account);
}

Result<std::unique_ptr<strategy::Runner>> CreateRunner(
    const std::string& strategy_name, const config::Configuration& cfg,
    std::unique_ptr<strategy::Strategy> strategy,
    const std::optional<trading::RiskLimits>& limits,
    const ComponentsFactory& make_components, const TradeLogFactory& make_log,
    const StateStoreFactory& make_state,
    const AccountFillsFactory& make_account_fills,
    const AccountSyncFactory& make_account_sync,
    const PaperAccountFactory& make_account) {
    if (!strategy) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "strategy: null strategy");
    }
    auto components = make_components(cfg);
    if (!components) {
        return WithContext(components.error(), "startup");
    }

    strategy::RunnerOptions options;
    options.risk = limits;
    if (options.risk && cfg.GetMode() == config::Mode::kPaper) {
        options.risk->shorts = cfg.GetPaperOptions().allow_short;
        options.risk->default_quote_asset =
            cfg.GetPaperOptions().default_quote_asset;
    }
    if (options.risk && cfg.GetMode() == config::Mode::kLive) {
        options.risk->watch_interval =
            cfg.GetProvider() == config::Provider::kKraken
                ? kKrakenLiveRiskWatchInterval
                : kLiveRiskWatchInterval;
    }
    options.cancel_entries_on_stop = true;
    if (cfg.GetMode() == config::Mode::kLive) {
        if (cfg.GetProvider() == config::Provider::kSchwab) {
            options.fill_poll_interval = kSchwabFillPollInterval;
        } else if (cfg.GetProvider() == config::Provider::kKraken) {
            options.fill_poll_interval = kKrakenFillPollInterval;
        }
    }
    auto account =
        TakeUpPaperAccount(cfg, *components, {{strategy_name, strategy.get()}},
                           make_account, options);
    if (!account) {
        return WithContext(account.error(), "paper account");
    }
    if (cfg.GetRecording().enabled) {
        // A paper run is recorded under the provider whose data it trades on
        // (the paper venue's own name is "paper"), so `runs.venue` tells
        // Binance.US paper runs from Kraken ones; mode tells paper from live.
        const std::string_view run_venue = cfg.GetMode() == config::Mode::kPaper
                                               ? components->data_source->Name()
                                               : components->venue->Name();
        auto log = make_log(cfg, strategy_name, std::string(run_venue));
        if (!log) {
            return WithContext(log.error(), "recording");
        }
        options.trade_log = *log;
        if (options.trade_log) {
            if (const auto run_id = options.trade_log->RunId()) {
                if (account->link_run) {
                    account->link_run(*run_id);
                }
                if (auto* binance =
                        dynamic_cast<trading::BinanceUSTradingVenue*>(
                            components->venue.get())) {
                    binance->SetRunId(*run_id);
                } else if (auto* kraken =
                               dynamic_cast<trading::KrakenTradingVenue*>(
                                   components->venue.get())) {
                    kraken->SetRunId(*run_id);
                } else if (auto* paper =
                               dynamic_cast<trading::PaperTradingVenue*>(
                                   components->venue.get())) {
                    paper->SetRunId(*run_id);
                }
            }
        }
        options.pnl_interval = cfg.GetRecording().pnl_interval;
        if (cfg.GetRecording().latency) {
            options.latency_interval = cfg.GetRecording().latency_interval;
        }
    }
    if (strategy->Needs().state && !options.state_store) {
        // Scoped by the provider (the paper venue's own name is "paper").
        auto store =
            make_state(cfg, std::string(components->data_source->Name()));
        if (store) {
            options.state_store = *store;
        } else if (cfg.GetMode() == config::Mode::kLive ||
                   store.error().category != ErrorCategory::kNotFound) {
            // Live, its loss caps must survive a restart; and a [database]
            // that is configured but cannot be reached is an error either
            // way, like recording.
            return WithContext(store.error(), "strategy state");
        } else {
            spdlog::warn("strategy state: {}; {} keeps none across restarts",
                         store.error().ToString(), strategy_name);
        }
    }
    // The starting cost basis is the recorder's, and the risk gate's for what
    // the strategy adopts at its start. Unrecorded, it is loaded for the gate
    // when the strategy may adopt and there is a [database]; if that cannot be
    // reached, the gate counts what is adopted at the startup price instead of
    // refusing the run.
    const bool gate_basis = !options.trade_log && options.risk.has_value() &&
                            strategy->MayAdopt() &&
                            cfg.GetDatabase().has_value();
    if ((options.trade_log || gate_basis) &&
        cfg.GetMode() == config::Mode::kLive &&
        cfg.GetProvider() != config::Provider::kSchwab &&
        components->venue->Name() != "paper") {
        options.account_symbols = cfg.GetSymbols();
        auto fills =
            make_account_fills(cfg, std::string(components->venue->Name()));
        if (fills) {
            options.starting_fills = std::move(*fills);
        } else if (gate_basis) {
            spdlog::warn(
                "account fills: {}; the risk gate counts what the strategy "
                "adopts at its start at the startup price",
                fills.error().ToString());
        } else if (fills.error().category == ErrorCategory::kNotFound) {
            options.starting_fills =
                [](trading::TradingVenue&,
                   const strategy::RunnerOptions::Clock& clock) {
                    return Result<strategy::RunnerOptions::StartingFills>(
                        strategy::RunnerOptions::StartingFills{clock(), {}});
                };
        } else {
            return WithContext(fills.error(), "account fills");
        }
    }
    std::shared_ptr<trading::TradingVenue> venue(std::move(components->venue));
    // Through the run's own venue instance: Kraken orders its private calls'
    // nonces with one lock per instance, and its rate counter is per
    // instance too. A paper venue has no account (HasSharedAccountFills is
    // false).
    if (options.trade_log && cfg.GetMode() == config::Mode::kLive &&
        venue->HasSharedAccountFills() &&
        cfg.GetRecording().account_sync_interval >
            std::chrono::milliseconds::zero()) {
        auto sync = make_account_sync(cfg, venue);
        if (sync) {
            options.account_sync = std::move(*sync);
            options.account_sync_interval =
                cfg.GetRecording().account_sync_interval;
        } else if (sync.error().category != ErrorCategory::kNotFound) {
            return WithContext(sync.error(), "account sync");
        }
    }
    auto runner = std::make_unique<strategy::Runner>(
        components->data_source, std::move(venue), std::move(strategy),
        options);
    if (const auto gate = runner->RiskGate()) {
        // The loss count starts here. If it cannot, trading without it would
        // be trading without the limit.
        if (auto baseline = gate->ResetDailyBaseline(); !baseline) {
            return WithContext(baseline.error(),
                               "cannot start the daily loss count");
        }
    }
    return runner;
}

namespace detail {

Result<Components> CreateActiveComponents(
    const config::Configuration& configuration,
    std::span<const types::Symbol> active_symbols) {
    switch (configuration.GetProvider()) {
        case config::Provider::kKraken:
            return BuildKraken(
                dynamic_cast<const config::KrakenConfiguration&>(configuration),
                active_symbols);
        case config::Provider::kBinanceUS:
            return BuildBinanceUS(
                dynamic_cast<const config::BinanceUSConfiguration&>(
                    configuration),
                active_symbols);
        case config::Provider::kSchwab:
            return BuildSchwab(
                dynamic_cast<const config::SchwabConfiguration&>(configuration),
                active_symbols);
        case config::Provider::kDatabento:
            return BuildDatabento(
                dynamic_cast<const config::DatabentoConfiguration&>(
                    configuration));
        case config::Provider::kIbkr:
            return BuildIbkr(
                dynamic_cast<const config::IbkrConfiguration&>(configuration));
    }
    return MakeError(ErrorCategory::kInternal, "unknown provider");
}

Result<Components> CreateAllComponents(
    const config::Configuration& configuration) {
    return CreateActiveComponents(configuration, configuration.GetSymbols());
}

}  // namespace detail

namespace {

std::filesystem::path DefaultLiveLockDir() {
    if (const char* override_dir = std::getenv("KESTREL_RUN_LOCK_DIR");
        override_dir && *override_dir != '\0') {
        return std::filesystem::path(override_dir);
    }
    if (const char* runtime_dir = std::getenv("XDG_RUNTIME_DIR");
        runtime_dir && *runtime_dir != '\0') {
        return std::filesystem::path(runtime_dir) / "kestrel";
    }
    return std::filesystem::path("/tmp/kestrel-locks-" +
                                 std::to_string(::getuid()));
}

std::optional<std::string> LiveAccountIdentity(
    const config::Configuration& cfg) {
    switch (cfg.GetProvider()) {
        case config::Provider::kBinanceUS: {
            const auto& b =
                dynamic_cast<const config::BinanceUSConfiguration&>(cfg);
            if (!b.Credentials() || b.Credentials()->api_key.empty()) {
                return std::nullopt;
            }
            return "binanceus|" + b.RestUrl() + "|" + b.Credentials()->api_key;
        }
        case config::Provider::kKraken: {
            const auto& k =
                dynamic_cast<const config::KrakenConfiguration&>(cfg);
            if (!k.Credentials() || k.Credentials()->api_key.empty()) {
                return std::nullopt;
            }
            return "kraken|" + k.RestUrl() + "|" + k.Credentials()->api_key;
        }
        case config::Provider::kSchwab: {
            const auto& s =
                dynamic_cast<const config::SchwabConfiguration&>(cfg);
            if (!s.Credentials() || s.Credentials()->app_key.empty()) {
                return std::nullopt;
            }
            if (!s.AccountNumber().empty()) {
                return "schwab|acct:" + s.AccountNumber();
            }
            std::error_code ec;
            const auto canon =
                std::filesystem::weakly_canonical(s.TokenFile(), ec);
            return "schwab|tok:" +
                   (ec ? s.TokenFile().string() : canon.string()) + "|" +
                   s.Credentials()->app_key;
        }
        case config::Provider::kDatabento:
        case config::Provider::kIbkr:
            return std::nullopt;
    }
    return std::nullopt;
}

std::string SanitizeLockSymbol(std::string_view symbol) {
    std::string out;
    out.reserve(symbol.size());
    for (unsigned char c : symbol) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    return out;
}

std::string ReadLockHolder(int fd) {
    char buf[128]{};
    const ssize_t n = ::pread(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) {
        return {};
    }
    std::string text(buf, static_cast<std::size_t>(n));
    while (!text.empty() &&
           (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
        text.pop_back();
    }
    return text;
}

}  // namespace

LiveRunLock::~LiveRunLock() {
    for (int fd : mFds) {
        if (fd >= 0) {
            (void)::close(fd);
        }
    }
}

LiveRunLock::LiveRunLock(LiveRunLock&& other) noexcept
    : mFds(std::exchange(other.mFds, {})) {}

LiveRunLock& LiveRunLock::operator=(LiveRunLock&& other) noexcept {
    if (this != &other) {
        for (int fd : mFds) {
            if (fd >= 0) {
                (void)::close(fd);
            }
        }
        mFds = std::exchange(other.mFds, {});
    }
    return *this;
}

Result<LiveRunLock> AcquireLiveRunLock(std::string_view strategy_name,
                                       const config::Configuration& cfg,
                                       std::span<const types::Symbol> symbols,
                                       const std::filesystem::path& lock_dir) {
    if (cfg.GetMode() != config::Mode::kLive) {
        return LiveRunLock{};
    }
    const auto identity = LiveAccountIdentity(cfg);
    if (!identity) {
        return LiveRunLock{};
    }

    const std::filesystem::path dir =
        lock_dir.empty() ? DefaultLiveLockDir() : lock_dir;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return MakeError(ErrorCategory::kInternal,
                         "cannot create live run lock directory " +
                             dir.string() + ": " + ec.message());
    }
    (void)::chmod(dir.c_str(), 0700);

    std::set<types::Symbol> norm_symbols;
    std::map<std::string, types::Symbol> pair_bases;
    for (const auto& raw : symbols) {
        const types::Symbol norm = types::NormalizeSymbol(raw).value_or(raw);
        norm_symbols.insert(norm);
        if (const auto parts = types::SplitSymbol(norm);
            parts && parts->quote) {
            pair_bases.try_emplace(parts->base, norm);
        }
    }

    struct LockTarget {
        std::string filename_key;
        std::string display;
    };
    std::vector<LockTarget> targets;
    targets.reserve(norm_symbols.size() + pair_bases.size());
    for (const auto& sym : norm_symbols) {
        targets.push_back(LockTarget{"sym-" + SanitizeLockSymbol(sym), sym});
    }
    // Also lock each pair's base asset on this host: Runner::CheckHoldings
    // reconciles account-wide base balances, so BTC/USDT and BTC/USD on the
    // same account would otherwise fight over the shared BTC balance.
    for (const auto& [base, via_sym] : pair_bases) {
        targets.push_back(
            LockTarget{"base-" + SanitizeLockSymbol(base),
                       "base asset " + base + " (for " + via_sym + ")"});
    }

    const std::string account_tag =
        util::HexEncode(util::Sha256(*identity)).substr(0, 16);
    const std::string provider =
        std::string(config::ToString(cfg.GetProvider()));
    const std::string stamp = "pid=" + std::to_string(::getpid()) +
                              " strategy=" + std::string(strategy_name) + "\n";

    LiveRunLock lock;
    for (const auto& target : targets) {
        const std::filesystem::path path =
            dir / (provider + "-" + account_tag + "-" + target.filename_key +
                   ".lock");
        const int fd = ::open(path.c_str(),
                              O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) {
            return MakeError(ErrorCategory::kInternal,
                             "cannot open live run lock " + path.string() +
                                 ": " + std::strerror(errno));
        }
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            const int err = errno;
            const std::string holder = ReadLockHolder(fd);
            (void)::close(fd);
            if (err == EWOULDBLOCK || err == EAGAIN) {
                return MakeError(
                    ErrorCategory::kRejected,
                    "another live run is already active on " + provider + " " +
                        target.display +
                        (holder.empty() ? "" : " (" + holder + ")") +
                        "; stop it before starting a second live run");
            }
            return MakeError(
                ErrorCategory::kInternal,
                "cannot lock " + path.string() + ": " + std::strerror(err));
        }
        if (::ftruncate(fd, 0) == 0 &&
            ::pwrite(fd, stamp.data(), stamp.size(), 0) < 0) {
            spdlog::debug("run lock stamp write failed: {}",
                          std::strerror(errno));
        }
        lock.mFds.push_back(fd);
    }
    return lock;
}

Result<LiveRunLock> AcquireLiveRunLock(const config::Configuration& cfg,
                                       const std::filesystem::path& lock_dir) {
    if (!cfg.HasMultiStrategies()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "config has no [[strategies]] entries");
    }
    if (cfg.GetMode() != config::Mode::kLive) {
        return LiveRunLock{};
    }
    auto session = BuildConfiguredSession(cfg);
    if (!session) {
        return std::unexpected(session.error());
    }
    if (auto ok = ValidateForRun(cfg, *session); !ok) {
        return std::unexpected(ok.error());
    }
    return AcquireLiveRunLock(JoinSlotLabels(*session), cfg, session->symbols,
                              lock_dir);
}

Result<LiveRunLock> AcquireLiveRunLock(const std::string& strategy_name,
                                       const config::Configuration& cfg,
                                       const std::filesystem::path& lock_dir) {
    if (cfg.HasMultiStrategies()) {
        if (!strategy_name.empty()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "cannot specify strategy '" + strategy_name +
                                 "' when [[strategies]] is configured");
        }
        return AcquireLiveRunLock(cfg, lock_dir);
    }
    if (cfg.GetMode() != config::Mode::kLive) {
        return LiveRunLock{};
    }
    auto limits = ResolveRiskLimits(strategy_name, cfg);
    if (!limits) {
        types::Error err = limits.error();
        err.message = "risk: " + err.message;
        return std::unexpected(std::move(err));
    }
    if (auto ok = ValidateForRun(cfg, *limits); !ok) {
        return std::unexpected(ok.error());
    }
    auto strategy = CreateStrategy(strategy_name, cfg);
    if (!strategy) {
        types::Error err = strategy.error();
        err.message = "strategy: " + err.message;
        return std::unexpected(std::move(err));
    }
    return AcquireLiveRunLock(strategy_name, cfg, (*strategy)->Needs().symbols,
                              lock_dir);
}

}  // namespace kestrel
