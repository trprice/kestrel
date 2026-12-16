#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/data/schwab_auth.hpp"
#include "kestrel/types/decimal.hpp"
#include "kestrel/types/error.hpp"
#include "kestrel/types/market_hours.hpp"
#include "kestrel/types/time.hpp"
#include "kestrel/util/retry.hpp"

namespace kestrel::data {

// The markets Schwab's movers endpoint ranks: three indexes, two exchanges,
// OTC, every index, every equity.
enum class MoversIndex {
    kDji,
    kCompx,
    kSpx,
    kNyse,
    kNasdaq,
    kOtcbb,
    kIndexAll,
    kEquityAll
};
// How it ranks them: by volume, by number of trades, or by percent change up
// or down.
enum class MoversSort {
    kVolume,
    kTrades,
    kPercentChangeUp,
    kPercentChangeDown
};

// The index as Schwab names it in the path ("$SPX", "NASDAQ", "EQUITY_ALL").
std::string_view ToSchwabId(MoversIndex index);
// The sort as Schwab names it in the query ("PERCENT_CHANGE_UP").
std::string_view ToSchwabId(MoversSort sort);
// Accepts Schwab's names, with or without the "$", in any case ("spx",
// "$SPX", "equity_all"). kInvalidArgument otherwise.
types::Result<MoversIndex> ParseMoversIndex(std::string_view text);
// Accepts "volume", "trades", "up" and "down", or Schwab's names, in any
// case. kInvalidArgument otherwise.
types::Result<MoversSort> ParseMoversSort(std::string_view text);
// Whether `frequency` is one Schwab's movers endpoint takes (0, 1, 5, 10, 30
// or 60). Schwab's documentation does not say what it measures; 0 is its
// default.
bool IsMoversFrequency(int frequency);

// One entry of a movers answer. Only the symbol is required; Schwab's other
// fields are kept when present.
struct Mover {
    std::string symbol;  // as Schwab spells it ("BRK/B")
    std::string description;
    std::optional<types::Decimal> last;
    std::optional<std::int64_t> volume;  // today's, in shares
    std::optional<std::int64_t> trades;
};

// What the screen reads from a quote (GET /quotes, fields quote, fundamental
// and reference). Any field Schwab leaves out is empty, as is a price it
// sends as 0.
struct ScreenQuote {
    std::string symbol;
    std::string description;
    std::string asset_type;      // assetMainType: "EQUITY", "OPTION", ...
    std::string asset_sub_type;  // assetSubType: "COE", "ETF", ...
    std::optional<types::Decimal> last;
    std::optional<types::Decimal> bid;
    std::optional<types::Decimal> ask;
    std::optional<types::Decimal> previous_close;  // closePrice
    std::optional<types::Decimal> open;
    std::optional<types::Decimal> high;
    std::optional<types::Decimal> low;
    std::optional<types::Decimal> high_52w;
    std::optional<types::Decimal> low_52w;
    std::optional<double> volume;          // today's total, shares
    std::optional<double> avg_volume_10d;  // fundamental avg10DaysVolume
    // quoteTime: when Schwab last updated the quote (a stale one is old).
    std::optional<types::Timestamp> quote_time;
};

// Reads Schwab's market movers and quotes for a stock screen. Read-only: two
// GETs, sent through SchwabApi (token and rate limit), each retried on a
// transient failure.
//
// Movers: GET /movers/{index}?sort=..&frequency=.., which ranks the market's
// top movers (Schwab gives about ten an answer).
//
// Quotes: GET /quotes?symbols=A,B,..&fields=quote,fundamental,reference, in
// batches of quote_batch symbols, returned in the order asked. Symbols Schwab
// does not know are left out (it lists them under "errors"), as are entries
// that are not objects.
class SchwabScreener {
   public:
    struct Options {
        std::string base_url = "https://api.schwabapi.com/marketdata/v1";
        util::RetryPolicy retry;
        util::Sleeper sleeper = util::DefaultSleep;
        std::size_t quote_batch = 100;  // symbols a quotes request
    };

    SchwabScreener(std::shared_ptr<SchwabApi> api, Options options);

    types::Result<std::vector<Mover>> Movers(MoversIndex index, MoversSort sort,
                                             int frequency);
    types::Result<std::vector<ScreenQuote>> Quotes(
        const std::vector<std::string>& symbols);

    // A movers answer: {"screeners":[{...}, ...]}. kParse if it is not an
    // object with a "screeners" array; entries without a symbol are skipped,
    // and a malformed number in an entry is left empty (only the symbol is
    // used).
    static types::Result<std::vector<Mover>> ParseMovers(std::string_view body);
    // A quotes answer: an object keyed by symbol. kParse if it is not an
    // object, or one of last, bid, ask, closePrice, totalVolume and
    // avg10DaysVolume is there but not a number; any other malformed field
    // (openPrice and 52WeekHigh included, which only the gap and 52-week-high
    // filters read) is left empty. A price of 0 or below, Schwab's for one it
    // has none of, is left empty too.
    static types::Result<std::vector<ScreenQuote>> ParseQuotes(
        std::string_view body);

   private:
    types::Result<std::string> Get(net::HttpRequest request,
                                   const std::string& what);

    std::shared_ptr<SchwabApi> mApi;
    Options mOptions;
};

// Which way a kept stock has moved since the previous close.
enum class ScreenDirection { kEither, kUp, kDown };
// "either", "up" or "down", in any case. kInvalidArgument otherwise.
types::Result<ScreenDirection> ParseScreenDirection(std::string_view text);

// What the kept stocks are ranked by, largest first (the spread narrowest
// first): the move either way, relative volume, pace, today's volume, the
// 10-day average dollar volume, the gap either way, the spread.
enum class ScreenOrder {
    kChange,
    kRelativeVolume,
    kPace,
    kVolume,
    kDollarVolume,
    kGap,
    kSpread
};
// "change", "rel-volume", "pace", "volume", "dollar-volume", "gap" or
// "spread", in any case. kInvalidArgument otherwise.
types::Result<ScreenOrder> ParseScreenOrder(std::string_view text);
std::string_view ToString(ScreenOrder order);

// What a screen keeps, and in what order. A limit of zero is not applied.
struct ScreenFilters {
    types::Decimal min_price = types::Decimal::FromInt(5);
    double min_avg_volume = 1'000'000;  // 10-day average, shares
    double min_dollar_volume = 0;       // 10-day average volume x last
    double max_spread_bps = 20;         // (ask - bid) over the midpoint
    double min_relative_volume = 0;     // today's volume over the average
    double min_pace = 0;                // relative volume over session gone
    double min_abs_change_pct = 0;      // |last - previous close|, percent
    double min_abs_gap_pct = 0;         // |open - previous close|, percent
    double max_below_high_pct = 0;      // under the 52-week high, percent
    ScreenDirection direction = ScreenDirection::kEither;
    bool equities_only = true;  // assetMainType EQUITY (stocks, ETFs)
    ScreenOrder order = ScreenOrder::kChange;
};

// A quote with what the screen works out from it. Each figure is empty when
// an input is missing (or zero, which Schwab sends for a price it has none
// of).
struct ScreenRow {
    ScreenQuote quote;
    std::optional<double> change_pct;       // from the previous close
    std::optional<double> gap_pct;          // open from the previous close
    std::optional<double> below_high_pct;   // last under the 52-week high
    std::optional<double> spread_bps;       // needs a bid and an ask
    std::optional<double> relative_volume;  // needs the 10-day average
    // Relative volume over the share of the regular session gone, so 1.0 is
    // an ordinary day's pace at any time of day. Empty before the open.
    std::optional<double> pace;
    std::optional<double> dollar_volume;  // 10-day average volume x last
};

// The share of the US regular session gone at `now`, from 0 at the open to 1
// at the close (on an early close, of the shorter session). 1 after the
// close and on a day the market is shut, whose volume is a whole session's;
// empty before the open on a trading day, when today's volume is only
// pre-market trading. The share is of time, not of volume: a day's volume is
// heaviest at the open and close, so a pace from it reads high in the first
// half hour and a little low at midday.
std::optional<double> SessionElapsed(const types::TradingCalendar& calendar,
                                     types::Timestamp now);

// The figures of one quote, with `session_elapsed` (SessionElapsed) for the
// pace.
ScreenRow MeasureQuote(const ScreenQuote& quote,
                       std::optional<double> session_elapsed);

struct ScreenResult {
    // By `ScreenFilters::order`; a stock without the figure last; then the
    // symbol.
    std::vector<ScreenRow> kept;
    // Each symbol left out, with the first filter it failed, in the order of
    // the quotes given.
    std::vector<std::pair<std::string, std::string>> dropped;
};

// Applies `filters` to `quotes`, in this order: type, price, average volume,
// dollar volume, spread, relative volume, pace, move, direction, gap,
// distance from the 52-week high. A filter whose input is missing fails (a
// quote without a price fails the price filter, one without a bid and ask a
// spread limit, one without an average the volume limits, every quote the
// pace limit before the open). Relative volume compares today's volume so
// far with a whole day's average, so it reads low early in the session;
// pace allows for that (see SessionElapsed).
ScreenResult ApplyScreen(const std::vector<ScreenQuote>& quotes,
                         const ScreenFilters& filters,
                         std::optional<double> session_elapsed = std::nullopt);

}  // namespace kestrel::data
