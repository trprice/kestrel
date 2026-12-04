#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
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

// Surrounding neighbor context when scanning a slice of one bar series, so
// incremental (`stream-bars --store`) and range (`bars --store`) imports check
// boundary bars against clean stored neighbors and preserved curated flags.
struct BarScanContext {
    // Clean close immediately before bars.front(); nullopt when bars.front()
    // is the series' first clean bar (judged on its own open/close body).
    std::optional<types::Decimal> prev_close = std::nullopt;
    // Clean open immediately after bars.back(); nullopt when no later clean
    // bar is stored.
    std::optional<types::Decimal> next_open = std::nullopt;
    // Existing curated kBad flags overlapping `bars` (such as a multi-bar
    // range): covered bars are excluded as neighbors and not re-emitted.
    std::span<const BarFlag> prior_bad_flags = {};
};

// Coarser-timeframe bar flagged by ScanBars, paired with the clean close
// before it (if any), for checking whether finer sub-bars carry its extreme
// (scripts/scan_bad_bars.sh, sub_bar_leaks).
struct CoarserBarAnomaly {
    types::Timeframe timeframe = types::Timeframe::kD1;
    types::Bar bar = {};
    std::optional<types::Decimal> prev_close = std::nullopt;
};

// Reconciled updates to `bar_flags` over `[reconcile_start, reconcile_end)`.
struct BarFlagReconciliation {
    std::vector<BarFlag> upsert;
    std::vector<types::Timestamp> remove_starts;
    std::size_t newly_flagged = 0;
};

// Scans `bars` in two passes by scripts/scan_bad_bars.sh's rules:
//   - Pass 1 flags impossible OHLCV shapes, weekend Schwab 1d bars, and >2x /
//     <0.5x open or close outliers as kBad, and >2x / <0.5x high or low spikes
//     as kWick (judging a series' first clean bar on its own open/close body),
//     leaving documented real market events unflagged.
//   - Pass 2 drops Pass-1 kBad bars and re-scans surviving bars so a dropped
//     bar's bogus close cannot shield an adjacent bar.
// Returns single-bar [open_time, open_time + step) flags, oldest first.
std::vector<BarFlag> ScanBars(std::string_view venue,
                              const types::Symbol& symbol,
                              types::Timeframe timeframe,
                              std::span<const types::Bar> bars,
                              const BarScanContext& context = {});

// Flags finer `bars` of `timeframe` as kWick when they carry a flagged coarser
// parent's >2x high or <0.5x low extreme and are not already covered by a
// bad/wick flag in `already_flagged` (scripts/scan_bad_bars.sh, sub_bar_leaks).
std::vector<BarFlag> ScanSubBarLeaks(
    std::string_view venue, const types::Symbol& symbol,
    types::Timeframe timeframe, std::span<const types::Bar> bars,
    std::span<const BarFlag> already_flagged,
    std::span<const CoarserBarAnomaly> coarser_anomalies);

// Reconciles `desired_auto_flags` over `[reconcile_start, reconcile_end)`
// against `existing_flags`: adds or updates single-bar auto-flags, clears
// single-bar auto-flags inside the window that are no longer desired and that
// `may_clear` allows (BarStore::Save allows those near a bar whose stored
// values changed), and never overwrites or deletes kMissing or hand-curated
// (multi-bar or manual) flags.
BarFlagReconciliation ReconcileBarFlags(
    std::chrono::seconds step, types::Timestamp reconcile_start,
    types::Timestamp reconcile_end, std::span<const BarFlag> existing_flags,
    std::span<const BarFlag> desired_auto_flags,
    const std::function<bool(const BarFlag&)>& may_clear);

// OHLCV bars in the `bars` TimescaleDB hypertable, keyed by
// (venue, symbol, timeframe, open_time). Writing a bar that already exists
// replaces it, so re-pulling a range or replaying a stream is harmless.
class BarStore {
   public:
    explicit BarStore(std::shared_ptr<Database> database)
        : mDatabase(std::move(database)) {}

    // Upserts raw `bars` as sent by the venue, checks the saved range and its
    // stored neighbors (including cross-timeframe sub-bar leaks) to update
    // `bar_flags`, and clears single-bar auto-flags the check no longer
    // raises near a bar this save changed, preserving kMissing and
    // hand-curated flags. A bar is changed when its stored values differ, or
    // when it is new with stored bars after it (a backfill or a filled gap,
    // not a stream's next bar); near is within two bars not flagged bad,
    // counted along the stored series. A finer timeframe's sub-bar leak is
    // cleared only when the coarser bar it matched is near a change. Saving
    // bars identical to those stored, or appending to the series, never
    // clears a flag. Returns how many bars were written; failing to update
    // the flags once the bars are written is logged, not returned.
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
    // The coarser bars a save changed, for a finer timeframe's refresh:
    // only sub-bar leaks matching a `timeframe` bar starting in `spans`
    // ([start, end), sorted, apart) may be cleared there.
    struct ChangedParent {
        types::Timeframe timeframe;
        std::vector<std::pair<types::Timestamp, types::Timestamp>> spans;
    };

    // Rechecks `timeframe`'s flags around [min_time, max_time]. With no
    // `parent` (the timeframe saved), auto-flags near the bars opening at
    // `changed` (sorted) may be cleared, and the finer timeframes are
    // refreshed too; with one, only its leaks.
    types::Result<void> RefreshFlagsInRange(
        const std::string& venue, const types::Symbol& symbol,
        types::Timeframe timeframe, types::Timestamp min_time,
        types::Timestamp max_time, std::span<const types::Timestamp> changed,
        const ChangedParent* parent);

    // Which of `bars`, about to be saved, change the stored series (see
    // Save), sorted; none when that cannot be read.
    std::vector<types::Timestamp> ChangedBars(
        const std::string& venue, const types::Symbol& symbol,
        types::Timeframe timeframe, std::span<const types::Bar> bars);

    types::Result<void> DeleteFlags(
        const std::string& venue, const types::Symbol& symbol,
        types::Timeframe timeframe, std::span<const types::Timestamp> starts);

    std::shared_ptr<Database> mDatabase;
};

}  // namespace kestrel::db
