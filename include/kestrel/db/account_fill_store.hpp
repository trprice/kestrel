#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kestrel/db/database.hpp"
#include "kestrel/trading/trading_venue.hpp"
#include "kestrel/types/orders.hpp"

namespace kestrel::trading {
class BinanceUSTradingVenue;
}

namespace kestrel::db {

// One row from `account_fills` joined against `run_orders`: carries the fill
// (with `client_order_id` filled in from `run_orders` when the venue's trade
// endpoint omitted it), whether Kestrel placed the order, and the `runs.run_id`
// when known.
struct AccountFill {
    types::Fill fill;
    bool kestrel = false;
    std::optional<std::int64_t> run_id;
};

// The fields of a fill CompareRunFills compares.
enum class FillField {
    kSymbol,
    kOrderId,
    kSide,
    kQuantity,
    kPrice,
    kFee,
    kFeeAsset,
};

// The column's name: "symbol", "order_id", "side", "quantity", "price",
// "fee" or "fee_asset".
std::string_view ToString(FillField field);

// A recorded run's fills set against the venue's fills of the run's orders
// (CompareRunFills). Fills are paired by fill ID, which both tables key on.
struct RunFillComparison {
    // A pair whose symbol, order ID, side, quantity, price, fee or fee asset
    // differ (compared as numbers, so 1.50 is 1.5); `fields` lists them.
    struct Mismatch {
        types::Fill run;
        types::Fill venue;
        std::vector<FillField> fields;
    };

    std::size_t matched = 0;  // pairs that agree
    std::vector<Mismatch> mismatched;
    // Venue fills of the run's orders the run did not record, up to its end
    // (or all of them while it runs).
    std::vector<types::Fill> missed;
    // Venue fills of the run's orders after it ended, which it could not
    // have seen (an order left open, such as a protective stop).
    std::vector<types::Fill> after_end;
    // Fills the run recorded that account_fills does not have, though their
    // symbol was synced past them.
    std::vector<types::Fill> not_on_venue;
    // Fills the run recorded, not in account_fills, on a symbol not synced
    // past them: the venue may have them all the same.
    std::vector<types::Fill> unsynced;

    // Nothing mismatched, missed or unknown to the venue. Fills after the
    // end are not counted, nor unsynced ones: those leave the check
    // incomplete rather than failed (RunFillCheck::Verifiable).
    bool Clean() const {
        return mismatched.empty() && missed.empty() && not_on_venue.empty();
    }
};

// Pairs `run_fills` (one run's `fills`) with `venue_fills` (account_fills
// rows of the run's orders) by fill ID; see RunFillComparison for where each
// fill lands. `ended_at` is the run's end (nullopt while it runs, or if it
// died); `synced_through` is through when each symbol's account_fills are
// known complete (AccountFillStore::MarkSynced), which tells a fill the venue
// lacks from one not synced yet. Fill times, the client order ID and
// maker/taker are not compared: a pushed fill and the venue's trade history
// may stamp or label one trade differently.
RunFillComparison CompareRunFills(
    std::span<const types::Fill> run_fills,
    std::span<const types::Fill> venue_fills,
    std::optional<types::Timestamp> ended_at,
    const std::map<types::Symbol, types::Timestamp>& synced_through);

// A recorded run's `runs` row.
struct RecordedRun {
    std::int64_t run_id = 0;
    std::string strategy;
    std::string venue;
    std::string mode;
    types::Timestamp started_at;
    std::optional<types::Timestamp> ended_at;
    std::vector<types::Symbol> symbols;
};

// What AccountFillStore::CheckRun found.
struct RunFillCheck {
    RecordedRun run;
    std::size_t run_fills = 0;    // rows in `fills`
    std::size_t venue_fills = 0;  // account_fills rows of the run's orders
    // The symbols the run was configured to trade or touched: from
    // `runs.symbols`, `pnl_snapshots`, `run_orders` and the fills compared.
    std::set<types::Symbol> symbols;
    // Through when each of `symbols` is known synced; absent if never.
    std::map<types::Symbol, types::Timestamp> synced_through;
    RunFillComparison comparison;

    // The earliest synced_through over `symbols`: fills of the run's orders
    // after it are not checked. nullopt if a symbol was never synced (or
    // the run recorded no symbols).
    std::optional<types::Timestamp> CheckedThrough() const;
    // Whether a clean comparison shows that nothing was missed: the run
    // ended, recorded at least one symbol, every symbol was synced through
    // its end, and no run fill is unsynced. Otherwise a fill the venue made
    // after the last sync, and the run missed, would not be in account_fills
    // to compare.
    bool Verifiable() const;
};

// The account's own trade history, as the venue reports it, in the
// `account_fills` table keyed by (venue, fill_id): every fill on the account,
// whether a Kestrel run, another program or a person placed the order. Unlike
// `fills` (what one run saw), it is not tied to a run, so it is the record to
// work out a starting holding's cost basis from and to check runs against.
// Writing a fill that is already stored changes nothing.
class AccountFillStore {
   public:
    explicit AccountFillStore(std::shared_ptr<Database> database)
        : mDatabase(std::move(database)) {}

    // Returns how many of `fills` were new.
    types::Result<std::size_t> Save(const std::string& venue,
                                    std::span<const types::Fill> fills,
                                    const std::stop_token& stop = {});

    // The newest fill time stored for `venue` and `symbol`; nullopt if none.
    types::Result<std::optional<types::Timestamp>> Newest(
        const std::string& venue, const types::Symbol& symbol) const;

    // from <= fill_time < to, oldest first; every symbol unless one is given.
    // Joins `run_orders` so an empty `account_fills.client_order_id` (Binance
    // myTrades) takes the recorded client order ID when Kestrel placed it.
    types::Result<std::vector<types::Fill>> Load(
        const std::string& venue, types::Timestamp from, types::Timestamp to,
        const std::optional<types::Symbol>& symbol = std::nullopt) const;

    // Records that a sync of `venue`'s `symbols` that started fetching at
    // `fetch_started` stored all it fetched: every fill before
    // `fetch_started - kLateFillMargin` is taken to be stored (the margin is
    // for a fill the venue shows late). A symbol's mark never moves back.
    // Returns the mark.
    types::Result<types::Timestamp> MarkSynced(
        const std::string& venue, std::span<const types::Symbol> symbols,
        types::Timestamp fetch_started);

    // The MarkSynced marks of `venue`'s `symbols`; a symbol never marked is
    // absent.
    types::Result<std::map<types::Symbol, types::Timestamp>> SyncedThrough(
        const std::string& venue, std::span<const types::Symbol> symbols) const;

    // Like Load, also reporting whether Kestrel placed each fill's order and
    // which `runs.run_id` it belonged to.
    types::Result<std::vector<AccountFill>> LoadWithRuns(
        const std::string& venue, types::Timestamp from, types::Timestamp to,
        const std::optional<types::Symbol>& symbol = std::nullopt) const;

    // Every fill stored for `venue` with fill_time <= up_to (and whose base or
    // quote asset is in `assets`, unless empty: a ZEC/BTC fill changes the BTC
    // held too), oldest first (ordered by fill_time, length(fill_id),
    // fill_id).
    types::Result<std::vector<types::Fill>> LoadUpTo(
        const std::string& venue, types::Timestamp up_to,
        std::span<const std::string> assets = {}) const;

    // Checks live run `run_id`'s `fills` against this table (on the run's
    // venue) with CompareRunFills. The run's orders are those in
    // `run_orders` under its run_id, those of its own fills (their fills from
    // 5 minutes before the run started, or from the start for an order
    // recorded under another run, which the run adopted, so the earlier
    // run's fills of it are not counted against this one), and those with
    // no run_id whose client order ID is `kst-<run_id>-...`,
    // placed (by `run_orders.placed_at`, or failing a row, filled) from 5
    // minutes before the run started to a day after it ended, as account
    // --backfill-orders matches them, so another database's run of the same
    // number is not this one. A fill the run recorded is also looked up by
    // its fill ID, whatever its order. kNotFound for no such run;
    // kInvalidArgument for a paper run, which has no account to check
    // against.
    types::Result<RunFillCheck> CheckRun(std::int64_t run_id) const;

   private:
    std::shared_ptr<Database> mDatabase;
};

using FillSync = types::FillSync;

// How long before a sync started fetching its mark is put: a fill the venue
// stamped just before the fetch may show in its trade history only later
// (Kraken's lag, Schwab's transactions), or be stamped by a clock a little
// off ours. A fill shown later than this is still missed until the next
// sync, whose start overlaps by kSyncOverlap.
inline constexpr std::chrono::minutes kLateFillMargin{5};
// How far before a symbol's mark (or newest stored fill) a sync starts
// fetching again, for fills reported late; those already stored come back
// and are skipped as duplicates.
inline constexpr std::chrono::hours kSyncOverlap{1};

// Where a sync of `venue`'s `symbols` has to start: the earliest, over the
// symbols, of kSyncOverlap before the symbol's MarkSynced mark, or failing a
// mark (a symbol last synced before the marks existed) before its newest
// stored fill, or `first_since` for a symbol with neither. The mark, not the
// newest fill, because Save writes in batches: a sync that failed part way
// may have stored newer fills than older ones it lost, and left no mark, so
// the next one must start where the last whole sync left off. The fallback
// to the newest fill has that weakness, once, for a symbol never marked.
types::Result<types::Timestamp> SyncStart(
    const AccountFillStore& store, const std::string& venue,
    const std::vector<types::Symbol>& symbols, types::Timestamp first_since,
    const std::stop_token& stop = {});

// Brings `store` up to date with `venue`'s fills for `symbols`
// (GetFillsForSymbols from SyncStart, so extra `[general] symbols` beyond a
// multi-slot venue's active set are fetched too), saved under venue.Name(),
// then MarkSynced through the time the fetch started (by `clock`). Run it
// again to top up; every run is incremental. If `stop` is requested, remaining
// pages and batches are cut off without calling MarkSynced. A caller that
// fetches the fills anyway can fetch from SyncStart (or earlier) itself, Save
// them and MarkSynced, instead of fetching twice.
types::Result<FillSync> SyncAccountFills(
    trading::TradingVenue& venue, AccountFillStore& store,
    const std::vector<types::Symbol>& symbols, types::Timestamp first_since,
    const std::function<types::Timestamp()>& clock = types::Now,
    const std::stop_token& stop = {});

using StartingFills = types::StartingFills;

// The stored history a live spot run works out its starting cost basis from:
// first tops `store` up with SyncAccountFills for `symbols` (from
// kFirstSyncDays before `clock()` for a symbol never synced), so trades since
// the last `account --store` are in it, then stamps `since = clock()` and
// returns LoadUpTo(venue.Name(), since, assets). Stamping `since` after the
// sync means no fill is counted twice: one the sync fetched is in the
// history (and the run's seen-fill set), not polled again; one after the
// fetch but before `since` is in neither, only in GetBalances(), so it is
// valued as wallet excess instead of at its own price. A failed sync is
// logged and the history stored so far is used; a failed load is returned.
inline constexpr int kFirstSyncDays = 7;
types::Result<StartingFills> SyncAndLoadStartingFills(
    trading::TradingVenue& venue, AccountFillStore& store,
    const std::vector<types::Symbol>& symbols,
    std::span<const std::string> assets,
    const std::function<types::Timestamp()>& clock = types::Now);

struct OrderBackfill {
    std::size_t from_run_orders = 0;  // filled locally without HTTP calls
    std::size_t checked = 0;          // looked up via GET /api/v3/order
    std::size_t kestrel = 0;          // Kestrel orders recorded in run_orders
    std::size_t matched_runs = 0;     // of kestrel, tied to a runs.run_id
    std::size_t external = 0;         // non-Kestrel orders marked on fills
    std::size_t failed = 0;           // venue lookup errors
};

// Storage interface for BackfillAccountOrders, separated from PostgreSQL so
// offline unit tests exercise the backfill loop and rate-limited HTTP lookups
// without a live database.
class OrderBackfillStore {
   public:
    virtual ~OrderBackfillStore() = default;
    virtual types::Result<std::size_t> CopyKnownClientOrderIds(
        const std::string& venue) = 0;
    virtual types::Result<std::vector<std::pair<types::Symbol, std::string>>>
    UncheckedOrders(const std::string& venue) = 0;
    // Resolves which `runs.run_id` placed a Kestrel order
    // `(venue, symbol, order_id)` with `client_order_id` at `placed_at`:
    // checks `kst-<run_id>-<tag4>-<seq>` (or legacy `kst-<run_id>-<seq>`)
    // against `runs` when `venue`, `mode = 'live'`, and `placed_at`
    // (`started_at - 5m` .. `ended_at + 24h`) match, then falls back to a
    // unique live `fills.run_id` for `(venue, symbol, order_id)` on older
    // random-tag orders, or nullopt if neither matches.
    virtual types::Result<std::optional<std::int64_t>> ResolveRunId(
        const std::string& venue, const types::Symbol& symbol,
        const std::string& order_id, const std::string& client_order_id,
        types::Timestamp placed_at) = 0;
    virtual types::Result<void> RecordKestrelOrder(
        const types::RecordedOrder& order) = 0;
    virtual types::Result<void> MarkExternalOrder(
        const std::string& venue, const types::Symbol& symbol,
        const std::string& order_id, const std::string& client_order_id) = 0;
};

// Looks up each distinct `(symbol, order_id)` in `account_fills` for
// `venue_name` (defaulting to `venue.Name()`) that has `NOT order_checked` and
// no row in `run_orders`, via `GET /api/v3/order` (weight 4 each). Kestrel
// orders (`kst-...`) are recorded in `run_orders` (matched to a verified local
// `runs.run_id` or unique live `fills.run_id` when present, else `run_id` NULL)
// and marked `order_checked = TRUE` with their `client_order_id` copied onto
// `account_fills`; non-Kestrel orders get their true venue `clientOrderId`
// (left empty when the venue order had none) and `order_checked = TRUE` on
// `account_fills` so re-running skips them without re-querying the venue.
types::Result<OrderBackfill> BackfillAccountOrders(
    trading::BinanceUSTradingVenue& venue, OrderBackfillStore& store,
    std::string_view venue_name = {});
types::Result<OrderBackfill> BackfillAccountOrders(
    trading::BinanceUSTradingVenue& venue, Database& database,
    std::string_view venue_name = {});

}  // namespace kestrel::db
