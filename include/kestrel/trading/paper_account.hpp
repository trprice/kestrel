#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "kestrel/types/decimal.hpp"
#include "kestrel/types/error.hpp"
#include "kestrel/types/orders.hpp"
#include "kestrel/types/symbol.hpp"
#include "kestrel/types/time.hpp"

namespace kestrel::trading {

// An open short of a paper account: what PaperTradingVenue tracks beside the
// negative balance.
struct PaperShort {
    std::string base_asset;
    types::Symbol symbol;
    std::string quote_asset;
    types::Decimal collateral;
    types::Decimal unsettled_borrow;
    types::Decimal borrow_carry;
    types::Timestamp last_accrual{};
    types::Decimal last_mark;
};

// All of a paper account that outlives the process ([paper] account). Open
// orders are not part of it: a run starts with none open, live as on paper,
// and each strategy places its stop again.
struct PaperAccountState {
    // How many of the newest fills are kept (recent_fills).
    static constexpr std::size_t kRecentFills = 200;

    // By asset, what orders lock included.
    std::map<std::string, types::Decimal> balances;
    std::vector<PaperShort> shorts;
    // Every symbol traded, flat ones included, with what it realized since
    // the account was opened.
    std::vector<types::Position> positions;
    // The newest fills, oldest first: for what is saved apart from the
    // account, and so can be a few fills behind it (the risk gate's
    // counters), to catch up from.
    std::vector<types::Fill> recent_fills;
    std::uint64_t next_order = 1;
    std::uint64_t next_oco = 1;
    std::uint64_t next_fill = 1;
};

// Where a PaperTradingVenue keeps its account. The venue calls Save from
// whichever thread changed the account, one call at a time, holding none of
// the locks its callers need.
class PaperAccountStore {
   public:
    virtual ~PaperAccountStore() = default;
    PaperAccountStore() = default;
    // An interface: implementations are held by pointer, never copied.
    PaperAccountStore(const PaperAccountStore&) = delete;
    PaperAccountStore& operator=(const PaperAccountStore&) = delete;

    struct NewFill {
        types::Fill fill;
        std::int64_t run_id = 0;  // zero: the run is not recorded
    };

    // Replaces the saved account with `state` and records `fills` (those
    // since the last successful Save), both or neither. Saving a fill twice
    // must not record it twice.
    virtual types::Result<void> Save(const PaperAccountState& state,
                                     std::span<const NewFill> fills) = 0;
    // Between saves: makes sure the account is still this process's (Lost
    // tells) and keeps others from opening it. An error means it could not
    // be checked now.
    virtual types::Result<void> Keep() = 0;
    // Another process has taken the account over: no Save will succeed again.
    virtual bool Lost() const = 0;
};

}  // namespace kestrel::trading
