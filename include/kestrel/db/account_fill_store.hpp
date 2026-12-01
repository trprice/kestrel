#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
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
                                    std::span<const types::Fill> fills);

    // The newest fill time stored for `venue` and `symbol`; nullopt if none.
    types::Result<std::optional<types::Timestamp>> Newest(
        const std::string& venue, const types::Symbol& symbol) const;

    // from <= fill_time < to, oldest first; every symbol unless one is given.
    // Joins `run_orders` so an empty `account_fills.client_order_id` (Binance
    // myTrades) takes the recorded client order ID when Kestrel placed it.
    types::Result<std::vector<types::Fill>> Load(
        const std::string& venue, types::Timestamp from, types::Timestamp to,
        const std::optional<types::Symbol>& symbol = std::nullopt) const;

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

   private:
    std::shared_ptr<Database> mDatabase;
};

struct FillSync {
    types::Timestamp since;  // where the fetch started
    std::size_t fetched = 0;
    std::size_t stored = 0;  // of those, new to the table
};

// Where a sync of `venue`'s `symbols` has to start: an hour before the oldest
// of the symbols' newest stored fills (for fills reported late; those already
// stored come back and are skipped as duplicates), or `first_since` for a
// symbol with none stored yet.
types::Result<types::Timestamp> SyncStart(
    const AccountFillStore& store, const std::string& venue,
    const std::vector<types::Symbol>& symbols, types::Timestamp first_since);

// Brings `store` up to date with `venue`'s fills for `symbols`: GetFills from
// SyncStart, saved under venue.Name(). Run it again to top up; every run is
// incremental. A caller that fetches the fills anyway can fetch from
// SyncStart (or earlier) itself and Save them, instead of fetching twice.
types::Result<FillSync> SyncAccountFills(
    trading::TradingVenue& venue, AccountFillStore& store,
    const std::vector<types::Symbol>& symbols, types::Timestamp first_since);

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
