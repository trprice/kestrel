#pragma once

#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/strategy/log_context.hpp"
#include "kestrel/strategy/state_store.hpp"
#include "kestrel/trading/paper_account.hpp"
#include "kestrel/trading/trading_venue.hpp"
#include "kestrel/types/error.hpp"
#include "kestrel/types/market.hpp"
#include "kestrel/types/market_hours.hpp"
#include "kestrel/types/symbol.hpp"
#include "kestrel/types/time.hpp"
#include "kestrel/types/timeframe.hpp"

namespace kestrel::strategy {

// What a strategy needs from the runner.
struct Requirements {
    std::vector<types::Symbol> symbols;
    // Closed-bar streams to subscribe to for every symbol; empty = none.
    std::vector<types::Timeframe> bar_timeframes;
    bool quotes = false;
    // Closed bars kept per (symbol, timeframe) and exposed through
    // Context::Bars. They are loaded with GetBars before OnStart, so the
    // strategy starts with a full window. At least 1 bar is always kept.
    std::size_t warmup_bars = 0;
    // Call OnTimer every this long of the runner's clock (simulated in a
    // backtest), whether or not anything arrives; zero for never.
    std::chrono::milliseconds timer_interval{0};
    // Whether the strategy keeps state across restarts (Context::State).
    bool state = false;
};

// What a strategy may touch. Valid only for the duration of a hook call.
class Context {
   public:
    virtual ~Context() = default;
    Context() = default;
    // An interface: implementations are held by pointer, never copied.
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    virtual types::Timestamp Now() const = 0;

    virtual trading::TradingVenue& Venue() = 0;

    virtual types::Result<types::SymbolInfo> SymbolInfo(
        const types::Symbol& symbol) = 0;

    // The last closed bars of the series (at most Requirements::warmup_bars),
    // oldest first. The span is invalidated by the next bar for that series.
    virtual std::span<const types::Bar> Bars(
        const types::Symbol& symbol, types::Timeframe timeframe) const = 0;

    // Whether the market can be traded now: the data source's hours
    // (DataSource::Hours), the regular session or the extended hours too. While
    // it is closed, orders are refused. Always true on a venue that never
    // closes.
    virtual bool MarketOpen() const { return true; }
    // The session open now, or else the next one, as [start, end). Nullopt on
    // a venue that never closes.
    virtual std::optional<types::MarketHours::Session> CurrentOrNextSession()
        const {
        return std::nullopt;
    }
    // The market's hours (DataSource::Hours), for a strategy that needs past
    // or future sessions, not only the current one; Regular() gives the
    // regular session alone. MarketHours::AlwaysOpen() on a venue that never
    // closes, and by default.
    virtual std::shared_ptr<const types::MarketHours> Hours() const {
        return types::MarketHours::AlwaysOpen();
    }

    // DataSource::Contract: the futures contract `symbol`'s data comes from
    // now, so a strategy can tell when it rolled; empty for anything else,
    // and by default.
    virtual std::string Contract(const types::Symbol& symbol) const {
        (void)symbol;
        return {};
    }

    // Where to keep state across restarts, when Requirements::state asked
    // for it and the run has a store (`run` with a [database]); null
    // otherwise, as in a backtest, where every run starts afresh.
    virtual StateStore* State() { return nullptr; }

    // With [paper] account, where to keep what goes with the saved account
    // (which orders are not part of), so the strategy can carry its trade on
    // after a restart; null for every other run, whose behaviour across
    // restarts is State()'s alone.
    virtual StateStore* AccountState() { return nullptr; }
    // The saved account this run continues, as it stood at the start; null
    // when there is none (a new account, any other run). All it holds and
    // has realized is its strategies' own doing, by fills: more to be relied
    // on than the strategy's saved state, which a crash can leave a fill
    // behind.
    virtual const trading::PaperAccountState* ResumedAccount() const {
        return nullptr;
    }
    // On a paper run, the newest quote of `symbol` the venue fills from;
    // nullopt before the first, and on any other venue.
    virtual std::optional<types::Quote> PaperQuote(
        const types::Symbol& symbol) const {
        (void)symbol;
        return std::nullopt;
    }

    // Starts tracking an active order the strategy adopted from GetOpenOrders
    // (after an unanswered placement), so its later state changes reach
    // OnOrderUpdate just like an order acknowledged by PlaceOrder or PlaceOco.
    virtual void TrackOrder(const types::OrderStatus&) {}

    // The quote cash, in `quote_asset`, the runner holds back for this
    // strategy's own open and unanswered buys: what it deducts from
    // Venue().GetBalances() for them, at the same prices. kUnsupported where
    // nothing tracks the orders (the strategy values them itself);
    // kNotFound while one of them has no price yet.
    virtual types::Result<types::Decimal> OwnBuyReserve(
        const std::string& quote_asset) {
        (void)quote_asset;
        return types::MakeError(types::ErrorCategory::kUnsupported,
                                "this context does not track orders");
    }

    // How much of `order_id` on `symbol` the venue has already reported filled
    // (via push or poll), even while its fill events are still queued for
    // delivery; zero where nothing tracks the orders.
    virtual types::Decimal VenueFilled(const types::Symbol& symbol,
                                       const std::string& order_id) {
        (void)symbol;
        (void)order_id;
        return {};
    }

    // The strategy's structured log context (its name, symbol and any
    // run-specific fields).
    virtual const LogContext& Log() const {
        static const LogContext kEmpty;
        return kEmpty;
    }
};

// Stands in for a strategy's entry signal, for a random-entry baseline
// (backtest --random-entries). A strategy that supports it asks at every bar
// where it could enter (flat, its filters passing, nothing working) and enters
// when the answer is true, keeping its own exits and sizing.
class EntryOverride {
   public:
    virtual ~EntryOverride() = default;
    EntryOverride() = default;
    EntryOverride(const EntryOverride&) = delete;
    EntryOverride& operator=(const EntryOverride&) = delete;

    // `signal`: whether the strategy's own rule enters on this bar.
    virtual bool Enter(const types::Symbol& symbol, bool signal) = 0;
};

// All hooks run on the runner's single strategy thread, one at a time, so a
// strategy needs no locking of its own. A hook that throws stops the strategy
// (see RunnerOptions::fail_on_hook_exception): OnStart fails startup, a
// backtest fails, and in `run` no more of its hooks run and it places no more
// orders. Hooks should return quickly: events queue up behind a slow one.
class Strategy {
   public:
    virtual ~Strategy() = default;
    Strategy() = default;
    // An interface: implementations are held by pointer, never copied.
    Strategy(const Strategy&) = delete;
    Strategy& operator=(const Strategy&) = delete;

    virtual std::string_view Name() const = 0;

    // Called once, before anything is subscribed.
    virtual Requirements Needs() const = 0;

    // After the warmup bars are loaded, before the first event.
    virtual void OnStart(Context&) {}
    // Each closed bar, in order. Bars missed during a disconnect are
    // backfilled, so open times are contiguous.
    virtual void OnBar(Context&, const types::Symbol&, types::Timeframe,
                       const types::Bar&) {}
    virtual void OnQuote(Context&, const types::Quote&) {}
    // Each fill of an order placed through the venue, partial fills included,
    // once. The runner finds fills by polling the venue, so they can arrive
    // some time after the order was accepted.
    virtual void OnFill(Context&, const types::Fill&) {}
    // An order the strategy placed (and that was still active when the venue
    // acknowledged it) or adopted with Context::TrackOrder changed state or
    // filled further. Its last call for an
    // order has a closed state (filled, cancelled, rejected or expired), so a
    // strategy waiting on an order learns of an asynchronous rejection or an
    // expiry here, and of a cancel it asked for. The runner finds updates by
    // polling the venue, so they can arrive some time after the change, and
    // intermediate states can be skipped. An order's update and its fills are
    // not ordered relative to each other. An acknowledgement that is already
    // closed produces no update: the strategy sees it in PlaceOrder's result.
    virtual void OnOrderUpdate(Context&, const types::OrderStatus&) {}
    // On a market that closes (see Context::MarketOpen), when a session opens.
    // Not called for a session already open when the runner starts.
    virtual void OnSessionOpen(Context&) {}
    // RunnerOptions::session_closing_lead (5 minutes) before a session closes
    // at `close`, while orders are still accepted: the time to flatten, say.
    // Called right after OnStart if the runner starts in that window.
    virtual void OnSessionClosing(Context&, types::Timestamp close) {
        (void)close;
    }
    // Every Requirements::timer_interval from OnStart, on the strategy thread
    // like every hook, so a strategy can act on time passing with nothing
    // arriving (a feed gone quiet). A tick due when an event arrives runs
    // just before it. A tick late behind a slow hook is not made up: the
    // next is due an interval after it ran. It ticks while the market is
    // closed too.
    virtual void OnTimer(Context&) {}
    // After the last event, when the runner stops.
    virtual void OnStop(Context&) {}

    // Base-asset holdings per symbol expected by the strategy (negative when
    // short), for Runner::Run()'s periodic account reconciliation; nullopt
    // when a custom strategy tracks none of its own.
    virtual std::optional<std::map<types::Symbol, types::Decimal>>
    HeldPositions() const {
        return std::nullopt;
    }
    // What the strategy took over at its start as its own and trades as if
    // it had bought it (adopt_holdings; market_maker's position carried over
    // in its saved state), per symbol, long quantities in base units. The
    // runner's risk gate counts it (RiskGatedVenue::AdoptPositions), so it
    // must be the strategy's own: coins it holds only as an account balance
    // (market_maker's starting inventory) are not. Read once, after OnStart,
    // or from inside the first order call the strategy makes in OnStart, so
    // it must not take a lock the strategy holds then. Default: nothing.
    virtual std::map<types::Symbol, types::Decimal> AdoptedPositions() const {
        return {};
    }
    // Whether AdoptedPositions can report anything this run, known before
    // OnStart from the strategy's parameters alone. When false, the factory
    // and runner skip the unrecorded starting-fills load, the starting
    // balances read, and the startup prices needed only for adopted holdings.
    // Default: false.
    virtual bool MayAdopt() const { return false; }
    // Whether the strategy carries its trades on when a run continues a saved
    // paper account (Context::ResumedAccount). The factory refuses [paper]
    // account for one that does not: it would leave what the account holds
    // unmanaged.
    virtual bool ContinuesAccount() const { return false; }
    // True while an immediate order or unconfirmed fill is actively settling,
    // so holdings reconciliation waits rather than comparing mid-settlement.
    virtual bool BusyWithOrders() const { return false; }

    // Routes the strategy's entry decisions through `entries` (not owned; it
    // must outlive the strategy's run), or back to its own signal when null.
    // False, ignoring it, for a strategy without that mode.
    virtual bool SetEntryOverride(EntryOverride* entries) {
        (void)entries;
        return false;
    }
};

}  // namespace kestrel::strategy
