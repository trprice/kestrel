#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include "kestrel/types/decimal.hpp"
#include "kestrel/types/market.hpp"
#include "kestrel/types/market_hours.hpp"

namespace kestrel::strategy {

// Bar patterns and indicators for strategies: pure functions over a window of
// closed bars, oldest first (Context::Bars). Each looks back from the newest
// bar and answers nullopt or false when the window is too short.

// High minus low.
types::Decimal Range(const types::Bar& bar);

// Whether the newest bar's range is narrower than each of the `n - 1` bars
// before it (n = 4 is "NR4"). An equal range is not narrower. False for n < 2
// or fewer than n bars.
bool IsNarrowRange(std::span<const types::Bar> bars, std::size_t n);

// Whether the newest bar is an inside bar: its high no higher and its low no
// lower than the bar before's. False with fewer than 2 bars.
bool IsInsideBar(std::span<const types::Bar> bars);

// The highest high and the lowest low of the newest `n` bars.
struct PriceRange {
    types::Decimal high;
    types::Decimal low;
    types::Decimal Height() const { return high - low; }
};
std::optional<PriceRange> RangeOf(std::span<const types::Bar> bars,
                                  std::size_t n);

// A trading range over the newest `n` bars (the deck's rectangle): its high
// (resistance) and low (support), and how many separate times the price came
// within `zone` of the height of each. A run of bars in a zone is one touch,
// and one wide bar can touch both. Nullopt with fewer than n bars, n = 0, or
// no height.
struct Rectangle {
    PriceRange range;
    std::size_t top_touches = 0;
    std::size_t bottom_touches = 0;
    // The "shortfall" that often precedes an upward break: since the last top
    // touch the price fell below the middle, but turned before touching the
    // bottom.
    bool shortfall_up = false;
};
std::optional<Rectangle> RectangleOf(std::span<const types::Bar> bars,
                                     std::size_t n, const types::Decimal& zone);

// A pipe bottom, or two-bar reversal, at the newest two bars: after a decline
// (the first makes a lower low than any of the `lookback` bars before it), the
// first closes in the lower quarter of its range and the second in the upper
// half of its own, and both are wider than those bars' average range. Its
// range spans both bars; the break is through the second bar's high. Nullopt
// when it is not one, or with lookback = 0 or fewer than lookback + 2 bars.
struct PipeBottom {
    PriceRange range;         // the higher high and lower low of the two
    types::Decimal breakout;  // the second bar's high
};
std::optional<PipeBottom> PipeBottomOf(std::span<const types::Bar> bars,
                                       std::size_t lookback);

// A failed breakdown (the long side of the deck's false breakout, or trap) at
// the newest bar: the bar before closed below the low of the `n` bars before
// the newest `within + 1`, and the newest closes back above that low, the
// first close back inside. The break must have started within those `within`
// bars, as the range's own closes are never below its low: the bars of a break
// that started earlier fall inside the range and lower its low, so the break
// is measured from a level it never closed below. Nullopt when it is
// not one, or with n or within = 0 or fewer than n + within + 1 bars.
struct FailedBreakdown {
    PriceRange range;             // the range that was broken
    types::Decimal false_low;     // the lowest low since the break
    types::Decimal reclaim_high;  // the newest bar's high
};
std::optional<FailedBreakdown> FailedBreakdownOf(
    std::span<const types::Bar> bars, std::size_t n, std::size_t within);

// A fair value gap (three-bar imbalance) at the newest three bars: the third
// bar's low is above the first bar's high, leaving a zone the first and third
// bars' ranges do not cover (only the middle bar traded there). `gap` is that
// zone (the third bar's low down to the first bar's high); `range` is the
// high and low of the three bars. Nullopt when there is no gap (or it is
// narrower than `min_gap`), with a negative `min_gap`, or with fewer than 3
// bars.
struct FairValueGap {
    PriceRange gap;    // the third bar's low and the first bar's high
    PriceRange range;  // the highest high and lowest low of the three bars
};
std::optional<FairValueGap> FairValueGapOf(std::span<const types::Bar> bars,
                                           const types::Decimal& min_gap = {});

// The swing points (pivots) of a window of bars, oldest first: a bar whose low
// is below the lows of the `strength` bars before it and no higher than those
// of the `strength` after it is a swing low, and likewise a swing high with
// its high (so a run of equal extremes counts once, at its first bar). The
// newest `strength` bars cannot be swings yet. Empty for strength = 0.
struct Swing {
    std::size_t index;     // in `bars`
    types::Decimal price;  // the bar's low, or its high
    bool high = false;
};
std::vector<Swing> SwingPoints(std::span<const types::Bar> bars,
                               std::size_t strength);

// A double (bottoms = 2) or triple (3) bottom in the newest `n` bars: its
// newest `bottoms` swing lows (SwingPoints, `strength`), each pair separated
// by a swing high, lie within `zone` of the pattern's height of each other.
// The neckline is the highest high strictly between the first and the last
// low (for a triple, the higher of its peaks, as the deck has it), and the
// height is the neckline less the lowest low. It has not broken out yet (no
// bar since the last low went above the neckline) nor failed (none fell below
// the lowest low by more than the zone; a smaller dip is allowed, and does not
// move the low). With bottoms = 2, a formed triple counts as its newest two
// lows. No prior decline is required. Nullopt when it is not one, or for
// bottoms < 2.
struct MultipleBottom {
    PriceRange range;  // the neckline and the lowest low
};
// The fewest bars that can hold `bottoms` swing lows of `strength` with a
// swing high between each pair.
std::size_t MultipleBottomBars(std::size_t bottoms, std::size_t strength);
std::optional<MultipleBottom> MultipleBottomOf(std::span<const types::Bar> bars,
                                               std::size_t n,
                                               std::size_t bottoms,
                                               std::size_t strength,
                                               const types::Decimal& zone);

// An inverse head-and-shoulders in the newest `n` bars: its newest three
// swing lows (SwingPoints, `strength`), a swing high between each pair, the
// middle one (the head) lower than the two beside it (the shoulders). The
// neckline runs through the highest high between the left shoulder and the
// head and the highest high between the head and the right shoulder, so it
// may slope; the height is the neckline less the head, measured at the head.
// The head must be below each shoulder by more than `zone` of the height (or
// it is a triple bottom), and each shoulder at least half the height below
// the neckline where it is. It has not broken out yet (no bar since the
// neckline's second point went above the line; bars between its points may
// rise above the chord, as a rally into a peak does) nor failed (none since the
// right shoulder fell below it by more than the zone). Nullopt when it is not
// one.
struct InverseHeadShoulders {
    PriceRange range;  // the neckline at the head, and the head
    // The level to buy above: the neckline at the bar after the newest, or the
    // newest bar's high if that is higher (a falling neckline can drop under
    // the price before it is broken).
    types::Decimal breakout;
};
std::optional<InverseHeadShoulders> InverseHeadShouldersOf(
    std::span<const types::Bar> bars, std::size_t n, std::size_t strength,
    const types::Decimal& zone);

// A triangle in the newest `n` bars, from its newest `touches` swing highs and
// newest `touches` swing lows (SwingPoints, `strength`; touches >= 2), which
// must overlap in time (the first low before the last high, and the first high
// before the last low). The lows rise, each above the one before. Ascending:
// the highs are flat, within `zone` of the height of the highest, which is the
// resistance. Symmetrical: the highs fall, each below the one before, and the
// resistance is the least-squares line through them, which may be fitted
// rather than through each. The height is the highest of those highs less the
// lowest of the lows. The lines must not have met by the next bar (the lows'
// line, fitted the same way, still under the resistance there). It has not
// broken out yet (no bar above the resistance since the `strength` bars after
// the last high, which are no higher than it) nor failed
// (none since the last low below it by more than the zone). Nullopt when it is
// not one.
enum class TriangleKind { kAscending, kSymmetrical };
struct Triangle {
    PriceRange range;  // the highest high and the lowest low used
    // The level to buy above: the resistance at the bar after the newest, or
    // the newest bar's high if that is higher.
    types::Decimal breakout;
    types::Decimal last_low;  // the newest swing low
};
// A lower bound on the bars that can hold a triangle of `touches`.
std::size_t TriangleBars(std::size_t touches, std::size_t strength);
std::optional<Triangle> TriangleOf(std::span<const types::Bar> bars,
                                   std::size_t n, TriangleKind kind,
                                   std::size_t touches, std::size_t strength,
                                   const types::Decimal& zone);

// A cup-and-handle in the newest `n` bars: two swing highs (SwingPoints,
// `strength`), the rims, with the cup between them: its highs no higher than
// the lower rim, the rims within `zone` of the depth (the right rim less the
// cup's lowest low) of each other, and rounded rather than a V, as at least
// two-fifths of the cup's bars have lows in the bottom third of its depth.
// The handle is every bar since the right rim: no more than half as many as
// the cup's, a pullback from the rim by more than the zone, but staying in
// the upper half of the depth, and not yet broken out (no bar above the right
// rim). Of the rims that make one, the deepest cup is used (the newest, on a
// tie), so a bounce in the handle back near the rim does not stand in for the
// cup before it. No prior advance is required. Nullopt when it is not one.
struct CupHandle {
    PriceRange range;           // the right rim and the cup's lowest low
    types::Decimal handle_low;  // the handle's lowest low
};
// The fewest bars that can hold a cup-and-handle of `strength`.
std::size_t CupHandleBars(std::size_t strength);
std::optional<CupHandle> CupHandleOf(std::span<const types::Bar> bars,
                                     std::size_t n, std::size_t strength,
                                     const types::Decimal& zone);

// The opening range: the high and low of a session's first `n` bars, answered
// on the newest bar when it is the n-th to open at or after `start` (the
// session's open), so once a session. The bar before them is needed to tell:
// nullopt on any other bar, with n = 0, or with fewer than n + 1 bars.
std::optional<PriceRange> OpeningRangeOf(std::span<const types::Bar> bars,
                                         std::size_t n, types::Timestamp start);

// The average close of the `period` bars ending `back` bars before the newest
// (back = 0: ending with it), to 8 decimal places.
std::optional<types::Decimal> Sma(std::span<const types::Bar> bars,
                                  std::size_t period, std::size_t back = 0);

// Indicators. Like Sma, each is the value at the bar `back` bars before the
// newest (back = 0: the newest), to 8 decimal places, and nullopt for a zero
// period or a window too short for it. The smoothed ones (Ema, Rsi, Atr,
// Keltner, Adx, Supertrend, Macd) use the whole window, not just its last
// `period` bars: they are seeded with a simple average of its first values
// and smoothed over the rest, so they depend a little on how long it is. The
// seed's influence fades as (1 - alpha)^bars, so give them warmup_bars of a
// few times the period for values that match a charting package's. They carry
// as many places between steps as the prices allow (17 under 1, 11 at six
// figures), so nothing overflows: values are good to the 8th place up to
// about 10^8, and to about 10^-7 at nine figures (BTC in KRW). A price-valued
// result under about 0.01 has few significant digits in 8 places.

// The exponential moving average of closes, alpha = 2 / (period + 1), seeded
// with the average of the window's first `period` closes. Needs period bars.
std::optional<types::Decimal> Ema(std::span<const types::Bar> bars,
                                  std::size_t period, std::size_t back = 0);

// Wilder's relative strength index, 0 to 100: 100 - 100 / (1 + average gain /
// average loss) of the close-to-close changes, the averages seeded with the
// first `period` changes and then smoothed with alpha = 1 / period. 100 when
// there were no losses, 50 when the price never moved. Needs period + 1 bars.
std::optional<types::Decimal> Rsi(std::span<const types::Bar> bars,
                                  std::size_t period = 14,
                                  std::size_t back = 0);

// The true range of `bar` after one that closed at `prev_close`: the largest
// of its range and its high's and low's distances from that close, so a gap
// counts.
types::Decimal TrueRange(const types::Bar& bar,
                         const types::Decimal& prev_close);

// Wilder's average true range: the true ranges (each bar after the first)
// averaged over `period`, then smoothed with alpha = 1 / period. Needs
// period + 1 bars.
std::optional<types::Decimal> Atr(std::span<const types::Bar> bars,
                                  std::size_t period = 14,
                                  std::size_t back = 0);

// The average true range as a plain mean: the true ranges of the newest
// `period` bars (each against the close of the bar before it) averaged,
// without Wilder's smoothing, so it depends on those bars alone. Needs
// period + 1 bars.
std::optional<types::Decimal> SimpleAtr(std::span<const types::Bar> bars,
                                        std::size_t period = 14,
                                        std::size_t back = 0);

// Kaufman's efficiency ratio (Smarter Trading, 1995), 0 to 1: the net change
// of the close over the newest `period` bars, |close - the close `period`
// bars before|, over the sum of the `period` absolute bar-to-bar changes.
// 1 for a straight line, near 0 for chop, 0 when the price did not move.
// Needs period + 1 bars.
std::optional<types::Decimal> EfficiencyRatio(std::span<const types::Bar> bars,
                                              std::size_t period = 10,
                                              std::size_t back = 0);

// Zarattini, Aziz and Barbon's noise area ("Beat the Market: An Effective
// Intraday Momentum Strategy for S&P500 ETF (SPY)", 2024) at the newest bar:
// sigma, the mean over the previous `days` sessions of |close / open - 1| at
// the same time into the session (that session's bar opening as long after
// its open as the newest bar does after today's; its open is the open of the
// bar starting at the session's open), and the bands
// max(today's open, the previous close) * (1 + sigma) and
// min(the same two) * (1 - sigma), where the previous close is the last
// close of the previous session in the window. Sessions are `hours`' (pass
// the regular session, MarketHours::Regular()); a bar outside one is passed
// over. A session without a bar at its open or at that time (an early close,
// a gap) is passed over and the one before it used. Nullopt for days = 0, an
// always-open market, a newest bar outside a session, today's opening bar or
// the previous close missing from the window, fewer than `days` usable
// sessions in it, or a price that is not positive. warmup_bars of
// days + 1 sessions of bars covers it when none is passed over (1,170
// 5-minute bars: 15 US regular sessions, today's included); give one more
// session for each that may be (noise_breakout's default is days + 2).
// sigma to 8 places; the bands from the unrounded
// sigma, to 8 places.
struct NoiseArea {
    types::Decimal sigma;
    types::Decimal upper;
    types::Decimal lower;
    types::Decimal open;            // today's
    types::Decimal previous_close;  // the previous session's last close
};
std::optional<NoiseArea> NoiseAreaOf(std::span<const types::Bar> bars,
                                     const types::MarketHours& hours,
                                     std::size_t days = 14,
                                     std::size_t back = 0);

// Bollinger bands: the `period`-bar average close (Sma) and `width` standard
// deviations of those closes (the population deviation, as Bollinger defines
// it) above and below it. Needs period bars; a negative width is an error
// (nullopt). upper and lower are middle plus and minus one rounded offset,
// width times the unrounded deviation.
struct BollingerBands {
    types::Decimal middle;
    types::Decimal upper;
    types::Decimal lower;
    types::Decimal deviation;  // the standard deviation of the closes
};
std::optional<BollingerBands> Bollinger(std::span<const types::Bar> bars,
                                        std::size_t period = 20,
                                        const types::Decimal& width = {2, 0},
                                        std::size_t back = 0);

// Keltner channels (Chester Keltner 1960, in the EMA/ATR form of Raschke and
// Connors, Street Smarts, 1995; StockCharts): the `ema_period` EMA of closes
// and `multiplier` `atr_period`-bar ATRs above and below it. Needs
// max(ema_period, atr_period + 1) bars; a negative multiplier is an error
// (nullopt). upper and lower are middle plus and minus one rounded offset,
// multiplier times the unrounded ATR.
struct KeltnerChannels {
    types::Decimal middle;
    types::Decimal upper;
    types::Decimal lower;
    types::Decimal atr;  // the atr_period-bar ATR
};
std::optional<KeltnerChannels> Keltner(
    std::span<const types::Bar> bars, std::size_t ema_period = 20,
    std::size_t atr_period = 10, const types::Decimal& multiplier = {2, 0},
    std::size_t back = 0);

// Wilder's directional movement system and average directional index (New
// Concepts in Technical Trading Systems, 1978), 0 to 100: +DM and -DM (the
// larger of high - prev_high and prev_low - low when positive, or both zero on
// a tie or inside bar) and TrueRange are seeded with the average of the first
// `period` transitions and smoothed with alpha = 1 / period; +DI and -DI are
// 100 times smoothed +DM and -DM over smoothed TrueRange (0 when TrueRange is
// 0); DX is 100 * |+DI - -DI| / (+DI + -DI) (0 when +DI + -DI is 0); and ADX
// smooths DX the same way over `period` values. Needs 2 * period bars
// (2 * period - 1 transitions).
struct AdxValue {
    types::Decimal adx;
    types::Decimal plus_di;
    types::Decimal minus_di;
};
std::optional<AdxValue> Adx(std::span<const types::Bar> bars,
                            std::size_t period = 14, std::size_t back = 0);

// Olivier Seban's Supertrend (Tout savoir sur le trading, 2009): basic upper
// and lower bands at (high + low) / 2 plus and minus `multiplier` `period`-bar
// ATRs, ratcheted from the first bar with an ATR so the upper band only falls
// until the prior close beat it and the lower band only rises until the prior
// close fell under it. Starts bearish at that first ATR bar unless its close
// is already above the upper band (matching TradingView's ta.supertrend inside
// the bands), flips bullish when a close exceeds the final upper band and
// bearish when a close falls below the final lower band; `value` is `lower`
// when bullish and `upper` when not. Needs period + 1 bars; a negative
// multiplier is an error (nullopt).
struct SupertrendValue {
    types::Decimal value;
    types::Decimal upper;
    types::Decimal lower;
    bool bullish = false;
};
std::optional<SupertrendValue> Supertrend(
    std::span<const types::Bar> bars, std::size_t period = 10,
    const types::Decimal& multiplier = {3, 0}, std::size_t back = 0);

// The sample standard deviation of the last `period` close-to-close
// returns (close / previous close - 1), times the square root of
// `periods_per_year` to annualize it (365 for daily crypto bars; 1 leaves it
// per bar), to 8 places. Needs period + 1 bars and period of at least 2;
// nullopt also for a close that is not positive, or periods_per_year of
// zero.
std::optional<types::Decimal> Volatility(std::span<const types::Bar> bars,
                                         std::size_t period,
                                         std::size_t periods_per_year = 1,
                                         std::size_t back = 0);

// MACD: the `fast` EMA of closes less the `slow` one (the line), the
// `signal`-period EMA of that line (seeded with the average of its first
// `signal` values), and the line less the signal (the histogram). The line
// starts once the slow EMA has `slow` bars, so this needs slow + signal - 1
// bars. Nullopt also unless fast < slow. The histogram is exactly line less
// signal as returned.
struct MacdValue {
    types::Decimal line;
    types::Decimal signal;
    types::Decimal histogram;
};
std::optional<MacdValue> Macd(std::span<const types::Bar> bars,
                              std::size_t fast = 12, std::size_t slow = 26,
                              std::size_t signal = 9, std::size_t back = 0);

// Session volume-weighted average price and standard deviation bands: the
// volume-weighted mean of typical price (high + low + close) / 3 over every
// bar up to `back` bars before the newest with open_time >= `start` (the
// session's open, e.g. 09:30 New York time) and, when `end` is set,
// open_time < `*end` (to bound regular trading hours when after-hours bars sit
// in the buffer). Give `warmup_bars` at least a full session (e.g. 390 bars
// for 1m US equity regular hours, or 780 with extended hours) so the session's
// open stays in the buffer. `deviation` is the volume-weighted population
// standard deviation of those typical prices (0 on a single traded bar or
// identical typical prices); `upper` and `lower` are `middle` plus and minus
// one rounded offset, `width` times the unrounded deviation. Quiet bars inside
// the session with zero volume contribute 0 weight without failing; nullopt
// when `bars.size() <= back`, `width` is negative, `end && *end <= start`, no
// bar falls in the session window, any included bar has negative volume, or
// total session volume is zero.
struct VwapBands {
    types::Decimal middle;     // volume-weighted average of (H + L + C) / 3
    types::Decimal upper;      // middle + rounded(width * unrounded_deviation)
    types::Decimal lower;      // middle - rounded(width * unrounded_deviation)
    types::Decimal deviation;  // volume-weighted population std dev of typical
    types::Decimal volume;     // total volume of the session bars included
};
std::optional<VwapBands> SessionVwap(
    std::span<const types::Bar> bars, types::Timestamp start,
    const types::Decimal& width = {2, 0}, std::size_t back = 0,
    std::optional<types::Timestamp> end = std::nullopt);

}  // namespace kestrel::strategy
