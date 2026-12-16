#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "kestrel/db/database.hpp"
#include "kestrel/types/decimal.hpp"
#include "kestrel/types/error.hpp"
#include "kestrel/types/time.hpp"

namespace kestrel::db {

// One symbol of a saved screen: kept (with its place in the order shown) or
// dropped (with the first filter it failed), and the quote and figures the
// screen saw. Empty fields were missing from the quote; a symbol Schwab did
// not quote has only its reason.
struct ScreenRecordRow {
    std::string symbol;
    bool kept = false;
    std::optional<int> rank;  // 1 for the first kept; empty when dropped
    std::string reason;       // empty when kept
    std::optional<types::Timestamp> quote_time;
    std::optional<types::Decimal> last;
    std::optional<types::Decimal> bid;
    std::optional<types::Decimal> ask;
    std::optional<types::Decimal> previous_close;
    std::optional<types::Decimal> open;
    std::optional<types::Decimal> high_52w;
    std::optional<double> volume;
    std::optional<double> avg_volume_10d;
    std::optional<double> change_pct;
    std::optional<double> gap_pct;
    std::optional<double> below_high_pct;
    std::optional<double> spread_bps;
    std::optional<double> relative_volume;
    std::optional<double> pace;
    std::optional<double> dollar_volume;

    bool operator==(const ScreenRecordRow&) const = default;
};

// A stock screen as it was run: when, what was asked and with which limits,
// how much of the regular session had gone (empty before the open), and every
// symbol it looked at.
struct ScreenRecord {
    std::int64_t screen_id = 0;  // set by Save; read by Load
    types::Timestamp taken_at;
    std::string venue;    // where the quotes came from ("schwab")
    std::string request;  // "movers of EQUITY_ALL by ..., 3 symbols given"
    std::string filters;  // "min_price=5 min_avg_volume=1000000 ..."
    std::optional<double> session_elapsed;
    std::vector<ScreenRecordRow> rows;
};

// Screens in `screens` and their symbols in `screen_rows`, so a morning's
// screen can be looked at again, or its picks checked against what they did
// afterwards.
class ScreenStore {
   public:
    explicit ScreenStore(std::shared_ptr<Database> database)
        : mDatabase(std::move(database)) {}

    // Saves the screen and its rows in one transaction; returns its id.
    // Symbols must be unique within a screen.
    types::Result<std::int64_t> Save(const ScreenRecord& screen);
    // The screen with `screen_id` (rows kept first, by rank, then dropped
    // by symbol), or nullopt if there is none.
    types::Result<std::optional<ScreenRecord>> Load(std::int64_t screen_id);

   private:
    std::shared_ptr<Database> mDatabase;
};

}  // namespace kestrel::db
