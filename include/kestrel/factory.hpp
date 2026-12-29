#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/config/configuration.hpp"
#include "kestrel/data/data_source.hpp"
#include "kestrel/strategy/runner.hpp"
#include "kestrel/strategy/strategy.hpp"
#include "kestrel/trading/risk_gate.hpp"
#include "kestrel/trading/trade_log.hpp"
#include "kestrel/trading/trading_venue.hpp"

namespace kestrel {

namespace data {
class SchwabApi;
}  // namespace data

// The two halves of a provider connection. Market data and order execution are
// separate objects: only the venue differs between paper and live mode.
struct Components {
    std::shared_ptr<data::DataSource> data_source;
    std::unique_ptr<trading::TradingVenue> venue;
};

namespace detail {
types::Result<Components> CreateAllComponents(
    const config::Configuration& configuration);
types::Result<Components> CreateActiveComponents(
    const config::Configuration& configuration,
    std::span<const types::Symbol> active_symbols);

struct CreateComponentsFn {
    types::Result<Components> operator()(
        const config::Configuration& configuration) const {
        return CreateAllComponents(configuration);
    }
    types::Result<Components> operator()(
        const config::Configuration& configuration,
        std::span<const types::Symbol> active_symbols) const {
        return CreateActiveComponents(configuration, active_symbols);
    }
};
}  // namespace detail

// Builds the provider's DataSource and a TradingVenue chosen by
// configuration.GetMode(): a PaperTradingVenue in paper mode, the provider's
// live venue in live mode (scoped to `active_symbols`, or
// configuration.GetSymbols() when omitted). Starts no streams (the Runner
// streams the quotes a paper venue needs). Callers use only the abstract
// interfaces.
//
// Live mode fails with kAuth if the provider's credentials are not configured.
// Schwab needs them in paper mode too, with a token file from `kestrel_app
// authorize`, since its market data is behind OAuth.
inline constexpr detail::CreateComponentsFn CreateComponents{};

// Just the provider's DataSource, for work that needs no venue (backtests).
// Schwab's needs its credentials and tokens, as above.
types::Result<std::shared_ptr<data::DataSource>> CreateDataSource(
    const config::Configuration& configuration);

// The Schwab API connection (OAuth token, renewed as needed, and the rate
// limit) for calls no DataSource makes, such as the screen's movers and
// quotes. kInvalidArgument unless the provider is Schwab; kAuth without the
// app's credentials or a token file, as for CreateDataSource.
types::Result<std::shared_ptr<data::SchwabApi>> CreateSchwabApi(
    const config::Configuration& configuration);

// Names accepted by CreateStrategy.
std::vector<std::string> StrategyNames();

// Builds the named strategy from the configuration's [strategy] parameters, or
// from `params` when given (backtest --sweep). kNotFound for an unknown name;
// kInvalidArgument for a missing, malformed or unknown parameter, or a symbol
// that is not in [general] symbols. Each strategy's parameters are listed in
// docs/strategies/.
types::Result<std::unique_ptr<strategy::Strategy>> CreateStrategy(
    const std::string& name, const config::Configuration& configuration,
    bool use_paper_quote_asset = false);
types::Result<std::unique_ptr<strategy::Strategy>> CreateStrategy(
    const std::string& name, const config::Configuration& configuration,
    const config::StrategyParams& params,
    bool use_paper_quote_asset = false);

// One validated slot built from a [[strategies]] entry.
struct ConfiguredStrategySlot {
    std::string label;
    std::string strategy_name;
    std::unique_ptr<strategy::Strategy> strategy;
    std::vector<types::Symbol> symbols;
    types::Decimal allocation;
    trading::RiskLimits risk_overrides;
};

// Validated multi-strategy session built from [[strategies]].
struct ConfiguredSession {
    std::vector<ConfiguredStrategySlot> slots;
    std::vector<types::Symbol> symbols;  // ordered deduplicated union U
    std::optional<trading::RiskLimits> risk;  // [risk] base limits
    bool has_effective_risk = false;  // [risk] or any [risk.<label>] limit
};

types::Result<ConfiguredSession> BuildConfiguredSession(
    const config::Configuration& configuration,
    bool use_paper_quote_asset = false);

// The risk limits for the named strategy: [risk] with [risk.<strategy>]
// overrides laid over it (see Configuration::GetRiskLimits). Absent when no
// limit applies. kInvalidArgument if a [risk.<name>] section names a strategy
// that does not exist, since a misspelled section would otherwise be ignored
// and its limits silently not applied. With [[strategies]], `strategy` and
// the sections name slot labels instead.
types::Result<std::optional<trading::RiskLimits>> ResolveRiskLimits(
    const std::string& strategy, const config::Configuration& configuration);

// The [risk] limits that apply to an order placed by hand (`kestrel_app
// order`): the symbol allowlist, the order, position and total notional,
// the symbol's share of equity, open orders and the price age. Loss,
// drawdown, order-count and stale-quote limits are left out: a process that
// places one order would count them from its own start, so they could never
// trip. Absent when none of these is set.
std::optional<trading::RiskLimits> ManualOrderLimits(
    const std::optional<trading::RiskLimits>& limits);

// Checks that the configuration may be used to trade (--run) with `limits`
// (from ResolveRiskLimits). Paper mode always passes. Live mode fails with
// kInvalidArgument unless `limits` is set, and with kNotImplemented if the
// provider's trading venue is still a stub; both are refused here, at
// startup, rather than at the first order.
types::Result<void> ValidateForRun(
    const config::Configuration& configuration,
    const std::optional<trading::RiskLimits>& limits);
types::Result<void> ValidateForRun(
    const config::Configuration& configuration,
    const ConfiguredSession& session);

// How CreateRunner gets its provider connection; CreateComponents by default.
// Tests pass one that returns fakes.
using ComponentsFactory =
    std::function<types::Result<Components>(const config::Configuration&)>;

// Where a run's fills and P&L are recorded: given the configuration, the
// strategy's name and the venue's (on a paper run, the data source's name
// rather than "paper", so `runs.venue` names the provider and `runs.mode`
// tells paper from live), returns the log the run writes to. The default,
// OpenTradeLog, connects to the [database], applies the migrations and starts
// a row in `runs`; it fails with kNotFound without a [database]. Tests pass
// one that returns a fake.
using TradeLogFactory =
    std::function<types::Result<std::shared_ptr<trading::TradeLog>>(
        const config::Configuration&, const std::string& strategy,
        const std::string& venue)>;

namespace detail {
types::Result<std::shared_ptr<trading::TradeLog>> OpenAllSymbolsTradeLog(
    const config::Configuration& configuration, const std::string& strategy,
    const std::string& venue);
types::Result<std::shared_ptr<trading::TradeLog>> OpenScopedTradeLog(
    const config::Configuration& configuration, const std::string& strategy,
    const std::string& venue, const std::vector<types::Symbol>& symbols);

struct OpenTradeLogFn {
    types::Result<std::shared_ptr<trading::TradeLog>> operator()(
        const config::Configuration& configuration,
        const std::string& strategy, const std::string& venue) const {
        return OpenAllSymbolsTradeLog(configuration, strategy, venue);
    }
    types::Result<std::shared_ptr<trading::TradeLog>> operator()(
        const config::Configuration& configuration,
        const std::string& strategy, const std::string& venue,
        const std::vector<types::Symbol>& symbols) const {
        return OpenScopedTradeLog(configuration, strategy, venue, symbols);
    }
};
}  // namespace detail

inline constexpr detail::OpenTradeLogFn OpenTradeLog{};

// Where a strategy that keeps state across restarts (Requirements::state)
// keeps it, for the provider named (the data source's name, so a paper run's
// state is apart from a live one's by the mode, not by the paper venue). The
// default, OpenStateStore, connects to the [database], applies the migrations
// and scopes the keys by venue and mode; it fails with kNotFound without a
// [database]. Tests pass a fake.
using StateStoreFactory =
    std::function<types::Result<std::shared_ptr<strategy::StateStore>>(
        const config::Configuration&, const std::string& venue)>;
types::Result<std::shared_ptr<strategy::StateStore>> OpenStateStore(
    const config::Configuration& configuration, const std::string& venue);

// Where a live spot run reads the venue's trade history (account_fills) to
// work out the starting holdings' cost basis for the recorder's P&L, and for
// the risk gate when the strategy may adopt at its start (Strategy::MayAdopt).
// The default, OpenAccountFills, connects to the [database] and applies the
// migrations; its loader syncs account_fills from the venue it is handed and
// then loads that venue's rows (db::SyncAndLoadStartingFills). It fails with
// kNotFound without a [database], in which case CreateRunner reconciles the
// wallet balances against an empty history instead of refusing the run.
using AccountFillsFactory =
    std::function<types::Result<strategy::RunnerOptions::StartingFillsLoader>(
        const config::Configuration&, const std::string& venue)>;
types::Result<strategy::RunnerOptions::StartingFillsLoader> OpenAccountFills(
    const config::Configuration& configuration, const std::string& venue);

// How a recorded live run keeps account_fills up to date while it runs
// (RunnerOptions::account_sync): given the configuration and the run's own
// venue instance, returns the sync. The default, OpenAccountSync, connects to
// the [database] on a connection of its own (so a sync never holds up the
// recorder's writes) and applies the migrations; its sync brings the
// [general] symbols' fills up to date through that venue
// (db::SyncAccountFills, from db::kFirstSyncDays back for a symbol never
// synced). The sync holds the venue weakly, so the run still owns it. It
// fails with kNotFound without a [database]. Tests pass a fake.
using AccountSyncFactory =
    std::function<types::Result<strategy::RunnerOptions::AccountSync>(
        const config::Configuration&,
        const std::shared_ptr<trading::TradingVenue>& venue)>;
types::Result<strategy::RunnerOptions::AccountSync> OpenAccountSync(
    const config::Configuration& configuration,
    const std::shared_ptr<trading::TradingVenue>& venue);

// A paper account opened for a run ([paper] account).
struct OpenedPaperAccount {
    std::shared_ptr<trading::PaperAccountStore> store;
    // As it was saved; nullopt for a new account.
    std::optional<trading::PaperAccountState> resumed;
    // What goes with the account: the strategies' state and the risk gate's
    // counters.
    std::shared_ptr<strategy::StateStore> state;
    // Marks a recorded run as one on this account, once it has claimed it.
    std::function<void(std::int64_t run_id)> link_run;
};
// Opens the account a paper run trades, for the data source `venue` and the
// strategy names or slot labels `strategies`. The default, OpenPaperAccount,
// keeps it in the [database] (db::PaperAccountStore) after applying the
// migrations. Tests pass a fake.
using PaperAccountFactory = std::function<types::Result<OpenedPaperAccount>(
    const config::Configuration&, const std::string& venue,
    const std::vector<std::string>& strategies)>;
types::Result<OpenedPaperAccount> OpenPaperAccount(
    const config::Configuration& configuration, const std::string& venue,
    const std::vector<std::string>& strategies);

// Builds everything `kestrel_app run` needs, ready for Runner::Run(): checks
// the configuration may trade (ValidateForRun), resolves the strategy's risk
// limits, builds the strategy, the provider connection (CreateComponents) and
// a Runner with the risk gate when limits apply, and starts the gate's
// daily-loss count. Any failure is returned, with a prefix saying which step
// failed, and nothing is left running. With `[recording] enabled` the runner
// records its fills and P&L through `make_log` (a failure to set that up is
// an error: a run that was asked to be recorded does not start unrecorded).
// A strategy that keeps state gets a store from `make_state`; without a
// [database] a live run is refused (its loss caps would restart from zero
// on each restart), and a paper run warns and keeps none. A recorded live
// run on a venue whose fills are account-wide (HasSharedAccountFills) syncs
// account_fills every [recording] account_sync_interval_ms through the sync
// from `make_account_sync` (failing to set it up fails, as recording does).
// With [paper] account, a paper run trades the account `make_account` opens,
// going on where it stood if it was traded before; it is refused if that
// cannot be done, if a strategy does not carry its trades on
// (Strategy::ContinuesAccount), or if the account holds a symbol none of them
// trades.
// The runner has no risk gate (see
// Runner::RiskGate) when no limits apply, which is allowed only in paper mode.
types::Result<std::unique_ptr<strategy::Runner>> CreateRunner(
    const std::string& strategy_name,
    const config::Configuration& configuration,
    const ComponentsFactory& make_components = CreateComponents,
    const TradeLogFactory& make_log = OpenTradeLog,
    const StateStoreFactory& make_state = OpenStateStore,
    const AccountFillsFactory& make_account_fills = OpenAccountFills,
    const AccountSyncFactory& make_account_sync = OpenAccountSync,
    const PaperAccountFactory& make_account = OpenPaperAccount);

// Overload accepting an already-built `strategy` and pre-validated `limits`
// (from ResolveRiskLimits + ValidateForRun), so `kestrel_app run` validates
// and builds the strategy once before acquiring LiveRunLock.
types::Result<std::unique_ptr<strategy::Runner>> CreateRunner(
    const std::string& strategy_name,
    const config::Configuration& configuration,
    std::unique_ptr<strategy::Strategy> strategy,
    const std::optional<trading::RiskLimits>& limits,
    const ComponentsFactory& make_components = CreateComponents,
    const TradeLogFactory& make_log = OpenTradeLog,
    const StateStoreFactory& make_state = OpenStateStore,
    const AccountFillsFactory& make_account_fills = OpenAccountFills,
    const AccountSyncFactory& make_account_sync = OpenAccountSync,
    const PaperAccountFactory& make_account = OpenPaperAccount);

// Multi-strategy [[strategies]] runner builders.
types::Result<std::unique_ptr<strategy::Runner>> CreateRunner(
    const config::Configuration& configuration);

types::Result<std::unique_ptr<strategy::Runner>> CreateRunner(
    const config::Configuration& configuration, ConfiguredSession session);

types::Result<std::unique_ptr<strategy::Runner>> CreateRunner(
    const config::Configuration& configuration,
    const ComponentsFactory& make_components,
    const TradeLogFactory& make_log = OpenTradeLog,
    const StateStoreFactory& make_state = OpenStateStore,
    const AccountFillsFactory& make_account_fills = OpenAccountFills,
    const AccountSyncFactory& make_account_sync = OpenAccountSync,
    const PaperAccountFactory& make_account = OpenPaperAccount);

// Host-local advisory OS file locks (flock) held for the lifetime of a live
// `run` on each `(provider, account, symbol)` and pair base asset the strategy
// trades, preventing two live runs sharing a lock directory from fighting over
// open orders, account fills, or shared base-asset balances. Paper runs hold
// no locks.
class LiveRunLock {
   public:
    LiveRunLock() = default;
    ~LiveRunLock();
    LiveRunLock(LiveRunLock&& other) noexcept;
    LiveRunLock& operator=(LiveRunLock&& other) noexcept;
    LiveRunLock(const LiveRunLock&) = delete;
    LiveRunLock& operator=(const LiveRunLock&) = delete;

    bool Empty() const { return mFds.empty(); }

   private:
    friend types::Result<LiveRunLock> AcquireLiveRunLock(
        std::string_view strategy_name,
        const config::Configuration& configuration,
        std::span<const types::Symbol> symbols,
        const std::filesystem::path& lock_dir);
    std::vector<int> mFds;
};

types::Result<LiveRunLock> AcquireLiveRunLock(
    std::string_view strategy_name, const config::Configuration& configuration,
    std::span<const types::Symbol> symbols,
    const std::filesystem::path& lock_dir = {});

types::Result<LiveRunLock> AcquireLiveRunLock(
    const std::string& strategy_name,
    const config::Configuration& configuration,
    const std::filesystem::path& lock_dir = {});

types::Result<LiveRunLock> AcquireLiveRunLock(
    const config::Configuration& configuration,
    const std::filesystem::path& lock_dir = {});

}  // namespace kestrel
