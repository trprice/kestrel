#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "kestrel/types/decimal.hpp"
#include "kestrel/types/error.hpp"
#include "kestrel/types/market.hpp"
#include "kestrel/types/orders.hpp"
#include "kestrel/types/symbol.hpp"
#include "kestrel/types/time.hpp"

namespace kestrel::backtest {

// The account at one moment of a backtest, valued in the quote asset.
struct EquityPoint {
    types::Timestamp time;
    types::Decimal equity;       // every balance at the marks below
    types::Decimal hold_equity;  // the starting balances at the same marks
    // In the order of BacktestSummary::symbols: each symbol's mark and the
    // base asset held.
    std::vector<types::Decimal> marks;
    std::vector<types::Decimal> held;
};

struct SymbolSummary {
    types::Symbol symbol;
    std::string base;
    types::Decimal first_mark;  // also the cost basis of the starting holding
    types::Decimal last_mark;
    types::Decimal start_held;  // base asset
    types::Decimal min_held;
    types::Decimal max_held;
    types::Decimal end_held;
};

// What the fills made against the mid some time after them: for a buy, (the
// mid then - the price) * quantity, and the reverse for a sell. Fees are not
// included. The markout at the fill itself is the spread captured, against
// the mid before the fill; how much it falls by a later horizon is adverse
// selection (the price moving against the fill), and the markout at the end
// is what the fills made in all, so it equals vs hold plus the fees when they
// are charged in the quote asset.
struct Markout {
    // Zero: at the fill. None: at the end of the backtest.
    std::optional<std::chrono::milliseconds> horizon;
    std::size_t fills = 0;  // fills with a mid before them and the horizon
                            // before the end
    types::Decimal pnl;     // quote asset
    types::Decimal volume;  // of those fills
    types::Decimal bps;     // pnl / volume, in basis points
};

// What a backtest made or lost. Amounts are in `quote_asset` and kept to 8
// decimal places; fractions are of the starting equity (return) or of the peak
// (drawdown), so 0.01 is 1%.
struct BacktestSummary {
    std::string quote_asset;
    std::vector<SymbolSummary> symbols;

    // From the first moment every balance held had a price to the end.
    types::Timestamp start_time;
    types::Timestamp end_time;
    types::Decimal start_equity;  // the starting balances at the first marks
    types::Decimal end_equity;
    types::Decimal return_fraction;
    // The starting balances valued at the last marks: what holding them,
    // without trading, would have ended with. end_equity - hold_equity is what
    // trading added.
    types::Decimal hold_equity;

    // The largest fall from a peak, checked at every price replayed.
    types::Decimal max_drawdown;
    types::Decimal max_drawdown_fraction;
    types::Timestamp drawdown_peak_time;
    types::Timestamp drawdown_trough_time;

    // Average cost, as PnlTracker works it out, with the starting holding at
    // its symbol's first mark. Fees are included. unrealized is the rest of
    // the change in equity.
    types::Decimal realized;
    types::Decimal unrealized;

    std::size_t fills = 0;
    std::size_t buys = 0;
    std::size_t sells = 0;
    std::size_t maker_fills = 0;
    std::size_t taker_fills = 0;
    types::Decimal volume;  // sum of price * quantity
    types::Decimal fees;    // in the quote asset (a base-asset fee at its fill
                            // price)
    // Fills that close (part of) a position, a sell of something held or a
    // buy covering a short, and those whose realized P&L (fee included) was
    // above zero: the rule RiskGatedVenue counts losing sells by.
    std::size_t closing_fills = 0;
    std::size_t winning_fills = 0;

    // At the fill, after each of SummaryBuilder::kMarkoutHorizons, and at
    // the end.
    std::vector<Markout> markouts;

    // Sampled: the first moment equity is known, then every
    // `sample_interval` from the backtest's start, and the end.
    std::vector<EquityPoint> curve;
};

struct SlotBacktestSummary {
    std::string label;
    std::string strategy;
    std::string quote_asset;
    types::Decimal allocation;
    types::Decimal realized;
    types::Decimal unrealized;
    types::Decimal net_pnl;
    // Present when allocation > 0: net_pnl / allocation (rescaled to 8
    // decimal places).
    std::optional<types::Decimal> return_on_allocation;
    std::size_t fills = 0;
    std::size_t buys = 0;
    std::size_t sells = 0;
    std::size_t maker_fills = 0;
    std::size_t taker_fills = 0;
    types::Decimal volume;
    types::Decimal fees;
    std::size_t closing_fills = 0;
    std::size_t winning_fills = 0;
    std::vector<Markout> markouts;
    std::vector<SymbolSummary> symbols;
};

namespace detail {

class MarkoutTracker {
   public:
    void Init(std::size_t symbol_count,
              std::span<const std::chrono::milliseconds> horizons);
    void RecordMark(std::size_t symbol_index, types::Timestamp time,
                    const types::Decimal& rounded_mark);
    void OnObservedTime(types::Timestamp time);
    void NoteFill(const types::Fill& fill,
                  std::span<const SymbolSummary> symbols);
    std::size_t RetainedMarks() const;
    std::vector<Markout> Finalize(types::Timestamp end,
                                  std::span<const types::Fill> fills,
                                  std::span<const SymbolSummary> symbols);

   private:
    struct PendingFill {
        std::size_t symbol_index = 0;
        types::Side side = types::Side::kBuy;
        types::Timestamp time;
        types::Decimal price;
        types::Decimal quantity;
        types::Decimal notional;
        bool pre_checked = false;
        std::vector<bool> done;
    };
    struct EndFill {
        std::size_t symbol_index = 0;
        types::Side side = types::Side::kBuy;
        types::Decimal price;
        types::Decimal quantity;
        types::Decimal notional;
    };
    struct AnonymousFillKey {
        types::Symbol symbol;
        types::Timestamp time;
        types::Side side = types::Side::kBuy;
        types::Decimal quantity;
        types::Decimal price;
        auto operator<=>(const AnonymousFillKey&) const = default;
    };
    using MarkHistory = std::deque<std::pair<types::Timestamp, types::Decimal>>;

    void NoteFillImpl(const types::Fill& fill,
                      std::span<const SymbolSummary> symbols);
    void Advance(types::Timestamp current_time, bool final_pass);
    void Prune(types::Timestamp current_time);

    std::vector<std::chrono::milliseconds> mHorizons;
    std::chrono::milliseconds mMaxHorizon{0};
    std::vector<MarkHistory> mMarkHistory;
    std::optional<types::Timestamp> mLatestObservedTime;
    std::vector<Markout> mMarkouts;
    std::deque<PendingFill> mPendingFills;
    std::vector<EndFill> mEndFills;
    std::unordered_set<std::string> mNotedFillIds;
    std::map<AnonymousFillKey, std::size_t> mNotedAnonymousFills;
};

}  // namespace detail

// Builds a BacktestSummary while a backtest replays. Call Observe after every
// bar or quote with that event's price and the venue's balances, NoteFill as
// fills happen so marks older than the markout horizons can be dropped, then
// Finish with the run's fills. Not thread-safe.
class SummaryBuilder {
   public:
    static constexpr std::chrono::milliseconds kMarkoutHorizons[] = {
        std::chrono::seconds(1), std::chrono::seconds(10),
        std::chrono::minutes(1), std::chrono::minutes(5)};

    // `symbols` are the strategy's; an equity symbol takes
    // `default_quote_asset` as its quote. kInvalidArgument when the symbols do
    // not share a quote asset, or a starting balance is neither that asset nor
    // a symbol's base, so it could not be valued. A `sample_interval` of zero
    // keeps no curve but the first and last points.
    static types::Result<SummaryBuilder> Create(
        const std::vector<types::Symbol>& symbols,
        const std::string& default_quote_asset,
        const std::map<std::string, types::Decimal>& start_balances,
        types::Timestamp start, std::chrono::milliseconds sample_interval);

    // `mark` is the price `symbol` is valued at from now on (none: keep the
    // last one); `balances` are the venue's after the event. For bars closing
    // together, pass all of their marks at once so equity and drawdown are not
    // measured on half-updated prices. A curve point due before `time` is
    // taken from the state before this call.
    void Observe(types::Timestamp time, const types::Symbol& symbol,
                 std::optional<types::Decimal> mark,
                 const std::vector<types::Balance>& balances);
    void Observe(
        types::Timestamp time,
        std::span<const std::pair<types::Symbol, types::Decimal>> marks,
        const std::vector<types::Balance>& balances);

    // Records a fill as it happens so Observe() can discard marks older than
    // the longest markout horizon. Finish() still takes the run's fills for
    // P&L and counts, and marks out any fill not already passed here whose
    // pre-fill mark is still in the retained window.
    void NoteFill(const types::Fill& fill);

    // Marks currently held across all symbols' markout tails.
    std::size_t RetainedMarks() const;

    // kNotFound if no moment had a price for every balance held.
    types::Result<BacktestSummary> Finish(
        types::Timestamp end, const std::vector<types::Fill>& fills);

    // Mid of the bid and ask, or the last trade when a side is missing.
    static std::optional<types::Decimal> MarkOf(const types::Quote& quote);

   private:
    SummaryBuilder() = default;

    std::optional<types::Decimal> Value(
        const std::map<std::string, types::Decimal>& balances) const;
    EquityPoint Point(types::Timestamp time) const;

    BacktestSummary mSummary;
    std::map<std::string, types::Decimal> mStartBalances;
    std::map<std::string, types::Decimal> mBalances;
    std::vector<std::optional<types::Decimal>> mMarks;  // by symbol index
    detail::MarkoutTracker mMarkouts;
    types::Timestamp mStart;
    std::chrono::milliseconds mInterval{0};
    types::Timestamp mNextSample;
    bool mValued = false;  // start_equity is known
    types::Decimal mEquity;
    types::Decimal mPeak;
    types::Timestamp mPeakTime;
};

// Builds per-slot attribution (`SlotBacktestSummary`) across a multi-slot
// backtest replay. Holdings on `symbols` are tracked strictly from `start_held`
// (zeroed when a base asset is used as any slot's quote bankroll in
// `session_quote_assets`) plus fills on `symbols`, never from shared venue
// balances. Not thread-safe.
class SlotSummaryBuilder {
   public:
    static types::Result<SlotSummaryBuilder> Create(
        std::string label, std::string strategy,
        const std::vector<types::Symbol>& symbols,
        const std::string& default_quote_asset,
        const types::Decimal& allocation,
        const std::map<std::string, types::Decimal>& start_balances,
        const std::set<std::string>& session_quote_assets = {});

    void Observe(types::Timestamp time, const types::Symbol& symbol,
                 std::optional<types::Decimal> mark);
    void Observe(
        types::Timestamp time,
        std::span<const std::pair<types::Symbol, types::Decimal>> marks);

    void NoteFill(const types::Fill& fill);

    std::size_t RetainedMarks() const;

    SlotBacktestSummary Finish(types::Timestamp end,
                               const std::vector<types::Fill>& all_fills);

   private:
    SlotSummaryBuilder() = default;

    SlotBacktestSummary mSummary;
    std::string mDefaultQuoteAsset = "USD";
    std::vector<std::optional<types::Decimal>> mMarks;
    detail::MarkoutTracker mMarkouts;
};

}  // namespace kestrel::backtest
