#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "kestrel/data/data_source.hpp"
#include "kestrel/db/database.hpp"
#include "kestrel/types/market.hpp"

namespace kestrel::db {

// A known problem in one series of `bars` (the bar_flags table), covering
// the bars with start <= open_time < end. Flags are kept beside the bars, not
// applied to them: what was stored stays as the venue sent it.
struct BarFlag {
    enum class Kind {
        kBad,      // bars to leave out: a bad open or close, an impossible
                   // shape, a misdated copy
        kWick,     // high and low cut to [min(open, close), max(open, close)]
        kMissing,  // a known range with no bars; logged, changes nothing
    };
    types::Timestamp start;
    types::Timestamp end;
    Kind kind = Kind::kBad;
    std::string reason;
};

// OHLCV bars in the `bars` TimescaleDB hypertable, keyed by
// (venue, symbol, timeframe, open_time). Writing a bar that already exists
// replaces it, so re-pulling a range or replaying a stream is harmless.
class BarStore {
   public:
    explicit BarStore(std::shared_ptr<Database> database)
        : mDatabase(std::move(database)) {}

    // Returns how many bars were written.
    types::Result<std::size_t> Save(const std::string& venue,
                                    const types::Symbol& symbol,
                                    types::Timeframe timeframe,
                                    std::span<const types::Bar> bars);

    // start <= open_time < end, oldest first.
    types::Result<std::vector<types::Bar>> Load(const std::string& venue,
                                                const types::Symbol& symbol,
                                                types::Timeframe timeframe,
                                                types::Timestamp start,
                                                types::Timestamp end);

    // Whether any bar is stored for the symbol and timeframe, at any time.
    types::Result<bool> Any(const std::string& venue,
                            const types::Symbol& symbol,
                            types::Timeframe timeframe);

    // Adds a flag, or replaces the one starting at the same time.
    types::Result<void> SaveFlag(const std::string& venue,
                                 const types::Symbol& symbol,
                                 types::Timeframe timeframe,
                                 const BarFlag& flag);

    // The flags overlapping [start, end), oldest first.
    types::Result<std::vector<BarFlag>> LoadFlags(const std::string& venue,
                                                  const types::Symbol& symbol,
                                                  types::Timeframe timeframe,
                                                  types::Timestamp start,
                                                  types::Timestamp end);

    // Callback for DataSource::StreamBars that stores each bar as it closes.
    // Failures are logged; the callback itself never throws.
    data::BarCallback MakeStreamSink(std::string venue);

   private:
    std::shared_ptr<Database> mDatabase;
};

}  // namespace kestrel::db
