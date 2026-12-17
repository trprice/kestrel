#include "kestrel/strategy/patterns.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <vector>

namespace kestrel::strategy {

using types::Decimal;

Decimal Range(const types::Bar& bar) { return bar.high - bar.low; }

namespace {

// Whether `bars` holds `count` bars ending `back` before the newest, without
// the sum overflowing.
bool Holds(std::span<const types::Bar> bars, std::size_t count,
           std::size_t back) {
    return back <= bars.size() && count <= bars.size() - back;
}

}  // namespace

bool IsNarrowRange(std::span<const types::Bar> bars, std::size_t n) {
    if (n < 2 || bars.size() < n) {
        return false;
    }
    const Decimal newest = Range(bars.back());
    const auto before = bars.last(n).first(n - 1);
    return std::ranges::all_of(
        before, [&](const types::Bar& bar) { return newest < Range(bar); });
}

bool IsInsideBar(std::span<const types::Bar> bars) {
    if (bars.size() < 2) {
        return false;
    }
    const types::Bar& mother = bars[bars.size() - 2];
    const types::Bar& inside = bars.back();
    return inside.high <= mother.high && inside.low >= mother.low;
}

std::optional<PriceRange> RangeOf(std::span<const types::Bar> bars,
                                  std::size_t n) {
    if (n == 0 || bars.size() < n) {
        return std::nullopt;
    }
    const auto window = bars.last(n);
    PriceRange range{window.front().high, window.front().low};
    for (const types::Bar& bar : window) {
        range.high = std::max(range.high, bar.high);
        range.low = std::min(range.low, bar.low);
    }
    return range;
}

std::optional<Rectangle> RectangleOf(std::span<const types::Bar> bars,
                                     std::size_t n, const Decimal& zone) {
    const auto range = RangeOf(bars, n);
    if (!range || range->Height().Sign() <= 0) {
        return std::nullopt;
    }
    const Decimal band = range->Height() * zone;
    const Decimal top = range->high - band;
    const Decimal bottom = range->low + band;
    const Decimal half(5, 1);  // 0.5
    const Decimal middle = range->low + range->Height() * half;
    Rectangle rect{*range};
    bool at_top = false;
    bool at_bottom = false;
    std::optional<std::size_t> last_top;
    std::optional<std::size_t> last_bottom;
    const auto window = bars.last(n);
    for (std::size_t i = 0; i < window.size(); ++i) {
        const bool top_now = window[i].high >= top;
        const bool bottom_now = window[i].low <= bottom;
        if (top_now) {
            rect.top_touches += at_top ? 0 : 1;
            last_top = i;
        }
        if (bottom_now) {
            rect.bottom_touches += at_bottom ? 0 : 1;
            last_bottom = i;
        }
        at_top = top_now;
        at_bottom = bottom_now;
    }
    // The shortfall turned before the bottom: a fall that reached it would be
    // a bottom touch after the last top touch, which this excludes.
    if (last_top && (!last_bottom || *last_bottom < *last_top)) {
        const auto after = window.subspan(*last_top + 1);
        rect.shortfall_up = std::ranges::any_of(
            after, [&](const types::Bar& bar) { return bar.low <= middle; });
    }
    return rect;
}

std::optional<PipeBottom> PipeBottomOf(std::span<const types::Bar> bars,
                                       std::size_t lookback) {
    if (lookback == 0 || bars.size() < lookback + 2) {
        return std::nullopt;
    }
    const types::Bar& first = bars[bars.size() - 2];
    const types::Bar& second = bars.back();
    const auto before = bars.last(lookback + 2).first(lookback);
    const Decimal first_range = Range(first);
    const Decimal second_range = Range(second);
    if (first_range.Sign() <= 0 || second_range.Sign() <= 0) {
        return std::nullopt;
    }
    Decimal ranges;
    for (const types::Bar& bar : before) {
        if (bar.low <= first.low) {
            return std::nullopt;  // not a new low: no decline into it
        }
        ranges += Range(bar);
    }
    // Wider than the average: range * lookback above the sum of the ranges.
    const Decimal n = Decimal::FromInt(static_cast<std::int64_t>(lookback));
    if (first_range * n <= ranges || second_range * n <= ranges) {
        return std::nullopt;
    }
    // The first closes in its lower quarter, the second in its upper half.
    if ((first.close - first.low) * Decimal::FromInt(4) > first_range ||
        (second.close - second.low) * Decimal::FromInt(2) < second_range) {
        return std::nullopt;
    }
    return PipeBottom{
        {std::max(first.high, second.high), std::min(first.low, second.low)},
        second.high};
}

std::optional<FailedBreakdown> FailedBreakdownOf(
    std::span<const types::Bar> bars, std::size_t n, std::size_t within) {
    if (n == 0 || within == 0 || bars.size() < n + within + 1) {
        return std::nullopt;
    }
    const auto recent = bars.last(within + 1);  // the break, then the newest
    const auto range = RangeOf(bars.first(bars.size() - within - 1), n);
    const types::Bar& newest = recent.back();
    const types::Bar& before = recent[recent.size() - 2];
    if (!range || before.close >= range->low || newest.close <= range->low) {
        return std::nullopt;
    }
    Decimal false_low = newest.low;
    for (const types::Bar& bar : recent) {
        false_low = std::min(false_low, bar.low);
    }
    return FailedBreakdown{*range, false_low, newest.high};
}

std::optional<FairValueGap> FairValueGapOf(std::span<const types::Bar> bars,
                                           const Decimal& min_gap) {
    if (bars.size() < 3 || min_gap.IsNegative()) {
        return std::nullopt;
    }
    const types::Bar& first = bars[bars.size() - 3];
    const types::Bar& third = bars.back();
    const PriceRange gap{third.low, first.high};
    if (gap.Height().Sign() <= 0 || gap.Height() < min_gap) {
        return std::nullopt;
    }
    return FairValueGap{gap, *RangeOf(bars, 3)};
}

std::vector<Swing> SwingPoints(std::span<const types::Bar> bars,
                               std::size_t strength) {
    std::vector<Swing> swings;
    if (strength == 0 || bars.size() < 2 * strength + 1) {
        return swings;
    }
    for (std::size_t i = strength; i + strength < bars.size(); ++i) {
        bool low = true;
        bool high = true;
        for (std::size_t k = 1; k <= strength; ++k) {
            low = low && bars[i].low < bars[i - k].low &&
                  bars[i].low <= bars[i + k].low;
            high = high && bars[i].high > bars[i - k].high &&
                   bars[i].high >= bars[i + k].high;
        }
        if (high) {
            swings.push_back({i, bars[i].high, true});
        }
        if (low) {
            swings.push_back({i, bars[i].low, false});
        }
    }
    return swings;
}

namespace {

// The value at bar `at` of the line through (`i1`, `p1`) and (`i2`, `p2`),
// i1 < i2, to 8 places.
Decimal LineAt(std::size_t i1, const Decimal& p1, std::size_t i2,
               const Decimal& p2, std::size_t at) {
    const auto run =
        static_cast<std::int64_t>(at) - static_cast<std::int64_t>(i1);
    return p1 +
           Decimal::Divide((p2 - p1) * Decimal::FromInt(run),
                           Decimal::FromInt(static_cast<std::int64_t>(i2 - i1)),
                           8, types::Rounding::kNearest);
}

// The index of the highest high strictly between `from` and `to` (the first,
// on a tie). from + 1 < to.
std::size_t HighestBetween(std::span<const types::Bar> bars, std::size_t from,
                           std::size_t to) {
    std::size_t best = from + 1;
    for (std::size_t i = from + 2; i < to; ++i) {
        if (bars[i].high > bars[best].high) {
            best = i;
        }
    }
    return best;
}

// Whether a swing high lies strictly between `from` and `to`.
bool PeakBetween(std::span<const Swing> swings, std::size_t from,
                 std::size_t to) {
    return std::ranges::any_of(swings, [&](const Swing& s) {
        return s.high && s.index > from && s.index < to;
    });
}

}  // namespace

std::size_t MultipleBottomBars(std::size_t bottoms, std::size_t strength) {
    // The first low needs `strength` bars before it and the last `strength`
    // after, and two swing lows are more than `strength` bars apart (each
    // must beat the other otherwise); a swing high fits between them.
    return 2 * strength + 1 + (bottoms - 1) * (strength + 1);
}

std::optional<MultipleBottom> MultipleBottomOf(std::span<const types::Bar> bars,
                                               std::size_t n,
                                               std::size_t bottoms,
                                               std::size_t strength,
                                               const Decimal& zone) {
    if (bottoms < 2 || n == 0 || bars.size() < n) {
        return std::nullopt;
    }
    const auto window = bars.last(n);
    const std::vector<Swing> swings = SwingPoints(window, strength);
    std::vector<Swing> lows;
    for (const Swing& swing : swings) {
        if (!swing.high) {
            lows.push_back(swing);
        }
    }
    if (lows.size() < bottoms) {
        return std::nullopt;
    }
    const auto chosen = std::span(lows).last(bottoms);
    const std::size_t first = chosen.front().index;
    const std::size_t last = chosen.back().index;
    // Each pair of lows must be separated by a peak: a swing high between.
    for (std::size_t k = 0; k + 1 < chosen.size(); ++k) {
        const std::size_t from = chosen[k].index;
        const std::size_t to = chosen[k + 1].index;
        if (!PeakBetween(swings, from, to)) {
            return std::nullopt;
        }
    }
    // The neckline: the highest high strictly between the first and the last
    // low (not the low bars' own highs: a wide bar into the first low would
    // put it where the rally between never went).
    Decimal neckline = window[first + 1].high;
    for (std::size_t i = first + 1; i < last; ++i) {
        neckline = std::max(neckline, window[i].high);
    }
    Decimal lowest = chosen.front().price;
    Decimal highest = chosen.front().price;
    for (const Swing& swing : chosen) {
        lowest = std::min(lowest, swing.price);
        highest = std::max(highest, swing.price);
    }
    const Decimal height = neckline - lowest;
    if (height.Sign() <= 0 || highest - lowest > height * zone) {
        return std::nullopt;  // no peak between, or bottoms too far apart
    }
    const Decimal floor = lowest - height * zone;
    for (const types::Bar& bar : window.subspan(last + 1)) {
        if (bar.high > neckline || bar.low < floor) {
            return std::nullopt;  // already broken out, or failed
        }
    }
    return MultipleBottom{{neckline, lowest}};
}

std::optional<InverseHeadShoulders> InverseHeadShouldersOf(
    std::span<const types::Bar> bars, std::size_t n, std::size_t strength,
    const Decimal& zone) {
    if (n == 0 || bars.size() < n) {
        return std::nullopt;
    }
    const auto window = bars.last(n);
    const std::vector<Swing> swings = SwingPoints(window, strength);
    std::vector<Swing> lows;
    for (const Swing& swing : swings) {
        if (!swing.high) {
            lows.push_back(swing);
        }
    }
    if (lows.size() < 3) {
        return std::nullopt;
    }
    const Swing& left = lows[lows.size() - 3];
    const Swing& head = lows[lows.size() - 2];
    const Swing& right = lows.back();
    if (!PeakBetween(swings, left.index, head.index) ||
        !PeakBetween(swings, head.index, right.index)) {
        return std::nullopt;
    }
    const std::size_t i1 = HighestBetween(window, left.index, head.index);
    const std::size_t i2 = HighestBetween(window, head.index, right.index);
    const Decimal& p1 = window[i1].high;
    const Decimal& p2 = window[i2].high;
    const auto line = [&](std::size_t at) {
        return LineAt(i1, p1, i2, p2, at);
    };
    const Decimal height = line(head.index) - head.price;
    if (height.Sign() <= 0) {
        return std::nullopt;
    }
    const Decimal margin = height * zone;
    const Decimal half = Decimal::Divide(height, Decimal::FromInt(2), 8,
                                         types::Rounding::kNearest);
    for (const Swing* shoulder : {&left, &right}) {
        if (shoulder->price - head.price <= margin ||
            line(shoulder->index) - shoulder->price < half) {
            return std::nullopt;  // a triple bottom, or a shallow shoulder
        }
    }
    const Decimal floor = right.price - margin;
    for (std::size_t i = i2 + 1; i < window.size(); ++i) {
        if (window[i].high > line(i) ||
            (i > right.index && window[i].low < floor)) {
            return std::nullopt;  // already broken out, or failed
        }
    }
    // The range is the neckline above the head down to the head, the height
    // the target is measured with, not the window's high and low.
    return InverseHeadShoulders{
        {head.price + height, head.price},
        std::max(line(window.size()), window.back().high)};
}

namespace {

// The least-squares line through swing points (at least two, at different
// bars), as its mean and slope.
class FittedLine {
   public:
    explicit FittedLine(std::span<const Swing> points)
        : mCount(static_cast<std::int64_t>(points.size())) {
        std::int64_t sxx = 0;
        Decimal sy;
        Decimal sxy;
        for (const Swing& p : points) {
            const auto x = static_cast<std::int64_t>(p.index);
            mSumX += x;
            sxx += x * x;
            sy += p.price;
            sxy += p.price * Decimal::FromInt(x);
        }
        const std::int64_t spread = (mCount * sxx) - (mSumX * mSumX);
        mSlope = Decimal::Divide(
            (sxy * Decimal::FromInt(mCount)) - (sy * Decimal::FromInt(mSumX)),
            Decimal::FromInt(spread), 10, types::Rounding::kNearest);
        mMean = Decimal::Divide(sy, Decimal::FromInt(mCount), 10,
                                types::Rounding::kNearest);
    }
    // The line at bar `at`, to 8 places.
    Decimal At(std::size_t at) const {
        const Decimal offset = Decimal::Divide(
            Decimal::FromInt((mCount * static_cast<std::int64_t>(at)) - mSumX),
            Decimal::FromInt(mCount), 10, types::Rounding::kNearest);
        return (mMean + (mSlope * offset))
            .Rescale(8, types::Rounding::kNearest);
    }

   private:
    std::int64_t mCount;
    std::int64_t mSumX = 0;
    Decimal mMean;
    Decimal mSlope;
};

}  // namespace

std::size_t TriangleBars(std::size_t touches, std::size_t strength) {
    return MultipleBottomBars(touches, strength) + 1;
}

std::optional<Triangle> TriangleOf(std::span<const types::Bar> bars,
                                   std::size_t n, TriangleKind kind,
                                   std::size_t touches, std::size_t strength,
                                   const Decimal& zone) {
    if (touches < 2 || n == 0 || bars.size() < n) {
        return std::nullopt;
    }
    const auto window = bars.last(n);
    std::vector<Swing> highs;
    std::vector<Swing> lows;
    for (const Swing& swing : SwingPoints(window, strength)) {
        (swing.high ? highs : lows).push_back(swing);
    }
    if (highs.size() < touches || lows.size() < touches) {
        return std::nullopt;
    }
    const auto top = std::span(highs).last(touches);
    const auto bottom = std::span(lows).last(touches);
    if (bottom.front().index >= top.back().index ||
        top.front().index >= bottom.back().index) {
        return std::nullopt;  // the highs and the lows do not overlap
    }
    Decimal highest = top.front().price;
    Decimal lowest_high = top.front().price;
    for (std::size_t k = 0; k < touches; ++k) {
        highest = std::max(highest, top[k].price);
        lowest_high = std::min(lowest_high, top[k].price);
        if (k > 0 && (bottom[k].price <= bottom[k - 1].price ||
                      (kind == TriangleKind::kSymmetrical &&
                       top[k].price >= top[k - 1].price))) {
            return std::nullopt;  // lows not rising, or highs not falling
        }
    }
    const Decimal height = highest - bottom.front().price;
    if (height.Sign() <= 0) {
        return std::nullopt;
    }
    const Decimal margin = height * zone;
    if (kind == TriangleKind::kAscending && highest - lowest_high > margin) {
        return std::nullopt;  // the highs are not flat
    }
    const FittedLine upper(top);
    const auto resistance = [&](std::size_t at) {
        return kind == TriangleKind::kAscending ? highest : upper.At(at);
    };
    const std::size_t next = window.size();
    if (FittedLine(bottom).At(next) >= resistance(next)) {
        return std::nullopt;  // the lines have met: past the apex
    }
    const Decimal floor = bottom.back().price - margin;
    // The `strength` bars after the last high are no higher than it, though a
    // falling line may already be under them.
    for (std::size_t i = top.back().index + strength + 1; i < next; ++i) {
        if (window[i].high > resistance(i)) {
            return std::nullopt;  // already broken out
        }
    }
    for (std::size_t i = bottom.back().index + 1; i < next; ++i) {
        if (window[i].low < floor) {
            return std::nullopt;  // failed
        }
    }
    return Triangle{{highest, bottom.front().price},
                    std::max(resistance(next), window.back().high),
                    bottom.back().price};
}

std::optional<CupHandle> CupHandleOf(std::span<const types::Bar> bars,
                                     std::size_t n, std::size_t strength,
                                     const Decimal& zone) {
    if (n == 0 || bars.size() < n) {
        return std::nullopt;
    }
    const auto window = bars.last(n);
    std::vector<Swing> highs;
    for (const Swing& swing : SwingPoints(window, strength)) {
        if (swing.high) {
            highs.push_back(swing);
        }
    }
    const auto third = [](const Decimal& d) {
        return Decimal::Divide(d, Decimal::FromInt(3), 8,
                               types::Rounding::kNearest);
    };
    std::optional<CupHandle> deepest;
    for (std::size_t r = highs.size(); r-- > 1;) {
        const Swing& right = highs[r];
        const auto handle = window.subspan(right.index + 1);
        Decimal handle_low = handle.front().low;
        bool broken = false;
        for (const types::Bar& bar : handle) {
            handle_low = std::min(handle_low, bar.low);
            broken = broken || bar.high > right.price;
        }
        if (broken) {
            continue;
        }
        for (std::size_t l = r; l-- > 0;) {
            const Swing& left = highs[l];
            const auto cup =
                window.subspan(left.index + 1, right.index - left.index - 1);
            const Decimal lower_rim = std::min(left.price, right.price);
            Decimal bottom = cup.front().low;
            bool contained = true;
            for (const types::Bar& bar : cup) {
                bottom = std::min(bottom, bar.low);
                contained = contained && bar.high <= lower_rim;
            }
            const Decimal depth = right.price - bottom;
            if (!contained || depth.Sign() <= 0) {
                continue;
            }
            const Decimal margin = depth * zone;
            const Decimal rims = left.price - right.price;
            if (rims.Abs() > margin || 2 * handle.size() > cup.size()) {
                continue;
            }
            const Decimal low_third = bottom + third(depth);
            const auto rounded = static_cast<std::size_t>(std::ranges::count_if(
                cup,
                [&](const types::Bar& bar) { return bar.low <= low_third; }));
            const Decimal half = Decimal::Divide(depth, Decimal::FromInt(2), 8,
                                                 types::Rounding::kNearest);
            if (5 * rounded < 2 * cup.size() ||
                right.price - handle_low <= margin ||
                handle_low < bottom + half) {
                continue;
            }
            if (!deepest || depth > deepest->range.Height()) {
                deepest = CupHandle{{right.price, bottom}, handle_low};
            }
        }
    }
    return deepest;
}

std::size_t CupHandleBars(std::size_t strength) {
    // `strength` bars before the left rim, a cup of at least 2·strength (the
    // rims are more than `strength` apart, and the cup twice the handle),
    // and a handle of `strength`.
    return (4 * strength) + 2;
}

std::optional<Decimal> Sma(std::span<const types::Bar> bars, std::size_t period,
                           std::size_t back) {
    if (period == 0 || !Holds(bars, period, back)) {
        return std::nullopt;
    }
    Decimal sum;
    for (const types::Bar& bar : bars.first(bars.size() - back).last(period)) {
        sum += bar.close;
    }
    return Decimal::Divide(sum,
                           Decimal::FromInt(static_cast<std::int64_t>(period)),
                           8, types::Rounding::kNearest);
}

std::optional<PriceRange> OpeningRangeOf(std::span<const types::Bar> bars,
                                         std::size_t n,
                                         types::Timestamp start) {
    // The window opens at or after the open, and the bar before it before.
    if (n == 0 || bars.size() <= n || bars[bars.size() - n].open_time < start ||
        bars[bars.size() - n - 1].open_time >= start) {
        return std::nullopt;
    }
    return RangeOf(bars, n);
}

namespace {

using types::Rounding;
__extension__ using i128 = __int128;           // GCC and Clang, as in Decimal
__extension__ using u128 = unsigned __int128;  // likewise

// What the indicators answer: 8 decimal places, like Sma.
constexpr int kOutScale = 8;

Decimal Trim(const Decimal& value, int scale) {
    return value.Scale() > scale ? value.Rescale(scale, Rounding::kNearest)
                                 : value;
}

Decimal Out(const Decimal& value) { return Trim(value, kOutScale); }

Decimal Count(std::size_t n) {
    return Decimal::FromInt(static_cast<std::int64_t>(n));
}

// The bars up to `back` before the newest.
std::span<const types::Bar> Window(std::span<const types::Bar> bars,
                                   std::size_t back) {
    return bars.first(bars.size() - back);
}

std::vector<Decimal> Closes(std::span<const types::Bar> bars) {
    std::vector<Decimal> closes;
    closes.reserve(bars.size());
    for (const types::Bar& bar : bars) {
        closes.push_back(bar.close);
    }
    return closes;
}

std::vector<Decimal> TrueRanges(std::span<const types::Bar> bars) {
    std::vector<Decimal> ranges;
    ranges.reserve(bars.size() - 1);
    for (std::size_t i = 1; i < bars.size(); ++i) {
        ranges.push_back(TrueRange(bars[i], bars[i - 1].close));
    }
    return ranges;
}

// The places a running average of `values` can carry: as many as an int64
// mantissa holds beside the largest value's integer digits, less one for
// headroom, and never fewer than the values' own places. 17 for prices
// under 1, 11 for six figures, 8 for nine (BTC in KRW), so a tiny price keeps
// its significant digits and a large one does not overflow.
int WorkScale(std::span<const Decimal> values) {
    Decimal largest;
    int places = 0;
    for (const Decimal& value : values) {
        largest = std::max(largest, value.Abs());
        places = std::max(places, value.Scale());
    }
    int digits = 0;
    for (auto whole = static_cast<u128>(largest.Mantissa()); whole >= 1;) {
        ++digits;
        whole /= 10;
    }
    digits = std::max(0, digits - largest.Scale());  // integer digits
    return std::clamp(std::max(Decimal::kMaxScale - 1 - digits, places), 0,
                      Decimal::kMaxScale);
}

// The smoothed average of `values` (at least `period` of them) at `scale`:
// the mean of the first `period`, then value += alpha * (next - value) for
// each one after. One entry per value from the period-th on.
std::vector<Decimal> Smoothed(std::span<const Decimal> values,
                              std::size_t period, const Decimal& alpha,
                              int scale) {
    Decimal sum;
    for (const Decimal& value : values.first(period)) {
        sum += value;
    }
    std::vector<Decimal> out;
    out.reserve(values.size() - period + 1);
    Decimal average =
        Decimal::Divide(sum, Count(period), scale, Rounding::kNearest);
    out.push_back(average);
    for (const Decimal& value : values.subspan(period)) {
        average = Trim(average + alpha * (value - average), scale);
        out.push_back(average);
    }
    return out;
}

std::vector<Decimal> Smoothed(std::span<const Decimal> values,
                              std::size_t period, const Decimal& alpha) {
    return Smoothed(values, period, alpha, WorkScale(values));
}

Decimal EmaAlpha(std::size_t period) {
    return Decimal::Divide(Decimal::FromInt(2), Count(period + 1),
                           Decimal::kMaxScale, Rounding::kNearest);
}

Decimal WilderAlpha(std::size_t period) {
    return Decimal::Divide(Decimal::FromInt(1), Count(period),
                           Decimal::kMaxScale, Rounding::kNearest);
}

// 100 * part / (part + rest) to kOutScale places, both at least zero and not
// both zero, from their mantissas in 128 bits, so neither magnitude nor
// scale can overflow it.
Decimal Percent(const Decimal& part, const Decimal& rest) {
    i128 a = part.Mantissa();
    i128 b = rest.Mantissa();
    for (int s = part.Scale(); s < rest.Scale(); ++s) {
        a *= 10;  // under 10^19 * 10^18
    }
    for (int s = rest.Scale(); s < part.Scale(); ++s) {
        b *= 10;
    }
    constexpr i128 kLimit = static_cast<i128>(1'000'000'000'000'000'000) *
                            1'000'000'000;  // 10^27: room for * 10^10
    while (a >= kLimit || b >= kLimit) {
        a /= 10;
        b /= 10;
    }
    const i128 numerator = a * 10'000'000'000;  // 100 * 10^kOutScale
    const i128 denominator = a + b;
    const i128 percent = (numerator + denominator / 2) / denominator;
    return Decimal(static_cast<std::int64_t>(percent), kOutScale);
}

// 100 * num / den to `scale` places (scale <= 15), num >= 0 and den > 0, from
// their mantissas in 128 bits so neither magnitude nor scale can overflow it.
Decimal RatioPercent(const Decimal& num, const Decimal& den,
                     int scale = kOutScale) {
    if (num.IsZero()) {
        return Decimal(0, scale);
    }
    i128 a = num.Mantissa();
    i128 b = den.Mantissa();
    for (int s = num.Scale(); s < den.Scale(); ++s) {
        a *= 10;  // under 10^19 * 10^18
    }
    for (int s = den.Scale(); s < num.Scale(); ++s) {
        b *= 10;
    }
    i128 factor = 100;
    for (int s = 0; s < scale; ++s) {
        factor *= 10;  // at most 10^17 for scale <= 15
    }
    constexpr i128 kMaxProduct = static_cast<i128>(1'000'000'000'000'000'000) *
                                 1'000'000'000'000'000'000;  // 10^36
    const i128 limit = kMaxProduct / factor;
    while ((a >= limit || b >= limit) && b >= 10) {
        a /= 10;
        b /= 10;
    }
    while (scale > 0 && a >= kMaxProduct / factor) {
        factor /= 10;
        --scale;
    }
    i128 percent = (a * factor + b / 2) / b;
    constexpr auto kMax = static_cast<i128>(INT64_MAX);
    while (scale > 0 && percent > kMax) {
        percent = (percent + 5) / 10;
        --scale;
    }
    return Decimal(static_cast<std::int64_t>(percent), scale);
}

// (a + b) / 2, exact where it fits in Decimal and rounded once to nearest
// where it does not, in 128 bits so large prices cannot overflow the sum.
Decimal Midpoint(const Decimal& a, const Decimal& b) {
    int scale = std::max(a.Scale(), b.Scale());
    i128 sum = a.Mantissa();
    i128 rhs = b.Mantissa();
    for (int s = a.Scale(); s < scale; ++s) {
        sum *= 10;
    }
    for (int s = b.Scale(); s < scale; ++s) {
        rhs *= 10;
    }
    sum += rhs;
    if (sum % 2 != 0 && scale < Decimal::kMaxScale) {
        sum *= 10;
        ++scale;
    }
    constexpr auto kMax = static_cast<i128>(INT64_MAX);
    constexpr auto kMin = static_cast<i128>(INT64_MIN);
    i128 divisor = 2;
    while (scale > 0) {
        const i128 half = sum >= 0 ? (sum + divisor / 2) / divisor
                                   : -((-sum + divisor / 2) / divisor);
        if (half >= kMin && half <= kMax) {
            return Decimal(static_cast<std::int64_t>(half), scale);
        }
        divisor *= 10;
        --scale;
    }
    const i128 half = sum >= 0 ? (sum + divisor / 2) / divisor
                               : -((-sum + divisor / 2) / divisor);
    return Decimal(static_cast<std::int64_t>(half), 0);
}

// The square root of sum / count (sum at least zero, count above zero), to
// 12 places where it fits and fewer where it does not, rounded to nearest:
// an integer square root of the quotient scaled by 10^(2 * scale), in 128
// bits, so six-figure prices squared lose nothing.
Decimal SqrtOfMean(const Decimal& sum, std::size_t count) {
    const auto mantissa = static_cast<u128>(sum.Mantissa());
    int digits = 0;
    for (u128 m = mantissa; m > 0; m /= 10) {
        ++digits;
    }
    // mantissa * 10^shift must stay under 10^38 (u128 holds 3.4e38).
    int scale = 12;
    while (scale > 0 && digits + 2 * scale - sum.Scale() > 38) {
        --scale;
    }
    u128 n = mantissa;
    for (int i = sum.Scale(); i < 2 * scale; ++i) {
        n *= 10;
    }
    for (int i = 2 * scale; i < sum.Scale(); ++i) {
        n /= 10;
    }
    const u128 c = count;
    n = (n + c / 2) / c;
    auto root = static_cast<u128>(std::sqrt(static_cast<long double>(n)));
    while (root > 0 && root * root > n) {
        --root;
    }
    while ((root + 1) * (root + 1) <= n) {
        ++root;
    }
    if (n - root * root > root) {  // past (root + 0.5)^2
        ++root;
    }
    constexpr auto kMax = static_cast<u128>(INT64_MAX);
    while (root > kMax) {
        root = (root + 5) / 10;
        --scale;
    }
    return Decimal(static_cast<std::int64_t>(root), scale);
}

constexpr std::array<u128, 39> MakePow10U() {
    std::array<u128, 39> table{};
    table[0] = 1;
    for (std::size_t i = 1; i < table.size(); ++i) {
        table[i] = table[i - 1] * 10;
    }
    return table;
}
constexpr auto kPow10U = MakePow10U();

u128 AbsU128(i128 value) {
    return value < 0 ? ~static_cast<u128>(value) + 1 : static_cast<u128>(value);
}

// Rounds `num / den` (den > 0) to nearest, ties away from zero, without
// `num + den / 2` or `2 * r` overflowing u128.
u128 DivNearestU(u128 num, u128 den) {
    const u128 q = num / den;
    const u128 r = num % den;
    return r >= den - r ? q + 1 : q;
}

u128 ScaleDownNearestU(u128 value, int drop) {
    if (drop <= 0) {
        return value;
    }
    if (drop >= static_cast<int>(kPow10U.size())) {
        return 0;
    }
    return DivNearestU(value, kPow10U[static_cast<std::size_t>(drop)]);
}

i128 WidenDecimal(const Decimal& value, int scale) {
    return static_cast<i128>(value.Mantissa()) *
           static_cast<i128>(
               kPow10U[static_cast<std::size_t>(scale - value.Scale())]);
}

// 3 * typical_price = high + low + close widened to `scale` (<= 18), exact
// and at most 3 * 2^63 * 10^18 < 2.77e37 < INT128_MAX.
i128 PriceSumAt(const types::Bar& bar, int scale) {
    return WidenDecimal(bar.high, scale) + WidenDecimal(bar.low, scale) +
           WidenDecimal(bar.close, scale);
}

u128 VolumeAt(const types::Bar& bar, int scale) {
    return static_cast<u128>(bar.volume.Mantissa()) *
           kPow10U[static_cast<std::size_t>(scale - bar.volume.Scale())];
}

// Fixed-width unsigned multi-word integer (64 * N bits, little-endian limbs)
// on the stack for exact, bar-order-independent SessionVwap accumulation.
template <std::size_t N>
struct UInt {
    std::array<std::uint64_t, N> limbs{};

    bool IsZero() const {
        return std::ranges::all_of(
            limbs, [](std::uint64_t limb) { return limb == 0; });
    }

    bool FitsU128() const {
        for (std::size_t i = 2; i < N; ++i) {
            if (limbs[i] != 0) {
                return false;
            }
        }
        return true;
    }

    u128 ToU128() const {
        return (static_cast<u128>(limbs[1]) << 64) |
               static_cast<u128>(limbs[0]);
    }

    void AddU128(u128 add) {
        u128 carry = add;
        for (std::size_t i = 0; i < N && carry > 0; ++i) {
            const u128 sum =
                static_cast<u128>(limbs[i]) + static_cast<std::uint64_t>(carry);
            limbs[i] = static_cast<std::uint64_t>(sum);
            carry = (carry >> 64) + (sum >> 64);
        }
    }

    template <std::size_t M>
    void Add(const UInt<M>& other) {
        static_assert(M <= N);
        u128 carry = 0;
        for (std::size_t i = 0; i < N; ++i) {
            const u128 rhs = i < M ? other.limbs[i] : 0;
            if (rhs == 0 && carry == 0) {
                if (i >= M) {
                    break;
                }
                continue;
            }
            const u128 sum = static_cast<u128>(limbs[i]) + rhs + carry;
            limbs[i] = static_cast<std::uint64_t>(sum);
            carry = sum >> 64;
        }
    }
};

UInt<2> FromU128(u128 value) {
    UInt<2> out;
    out.limbs[0] = static_cast<std::uint64_t>(value);
    out.limbs[1] = static_cast<std::uint64_t>(value >> 64);
    return out;
}

template <std::size_t N>
bool AtLeast(const UInt<N>& a, const UInt<N>& b) {
    for (std::size_t i = N; i-- > 0;) {
        if (a.limbs[i] != b.limbs[i]) {
            return a.limbs[i] > b.limbs[i];
        }
    }
    return true;
}

// `a - b` for `a >= b`.
template <std::size_t N>
UInt<N> SubUInt(const UInt<N>& a, const UInt<N>& b) {
    UInt<N> out;
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const u128 sub = static_cast<u128>(b.limbs[i]) + borrow;
        if (static_cast<u128>(a.limbs[i]) >= sub) {
            out.limbs[i] = static_cast<std::uint64_t>(a.limbs[i] - sub);
            borrow = 0;
        } else {
            out.limbs[i] = static_cast<std::uint64_t>(
                (static_cast<u128>(1) << 64) + a.limbs[i] - sub);
            borrow = 1;
        }
    }
    return out;
}

template <std::size_t A, std::size_t B>
UInt<A + B> MulUInt(const UInt<A>& a, const UInt<B>& b) {
    UInt<A + B> out;
    for (std::size_t i = 0; i < A; ++i) {
        if (a.limbs[i] == 0) {
            continue;
        }
        u128 carry = 0;
        for (std::size_t j = 0; j < B; ++j) {
            const u128 prod = static_cast<u128>(a.limbs[i]) * b.limbs[j] +
                              out.limbs[i + j] + carry;
            out.limbs[i + j] = static_cast<std::uint64_t>(prod);
            carry = prod >> 64;
        }
        out.limbs[i + B] = static_cast<std::uint64_t>(carry);
    }
    return out;
}

template <std::size_t N>
struct DivResult {
    UInt<N> quot;
    u128 rem = 0;
};

// Exact quotient and remainder of `num / den` for 0 < den < 2^127. Since
// `rem < den < 2^127`, `(rem << 1) | bit` stays strictly under 2^128.
template <std::size_t N>
DivResult<N> DivRemU128(const UInt<N>& num, u128 den) {
    DivResult<N> out;
    for (std::size_t limb = N; limb-- > 0;) {
        const std::uint64_t word = num.limbs[limb];
        if (word == 0 && out.rem == 0) {
            continue;
        }
        for (int bit = 63; bit >= 0; --bit) {
            out.rem = (out.rem << 1) | ((word >> bit) & 1U);
            if (out.rem >= den) {
                out.rem -= den;
                out.quot.limbs[limb] |= (std::uint64_t{1} << bit);
            }
        }
    }
    return out;
}

// Exact floor(sqrt(n)) in pure 128-bit integer arithmetic (Newton's method
// from a power-of-two upper bound).
u128 FloorSqrtU128(u128 n) {
    if (n == 0) {
        return 0;
    }
    int bits = 0;
    for (u128 m = n; m > 0; m >>= 1) {
        ++bits;
    }
    u128 root = static_cast<u128>(1) << ((bits + 1) / 2);
    for (;;) {
        const u128 next = (root + n / root) >> 1;
        if (next >= root) {
            break;
        }
        root = next;
    }
    return root;
}

}  // namespace

std::optional<Decimal> Ema(std::span<const types::Bar> bars, std::size_t period,
                           std::size_t back) {
    if (period == 0 || !Holds(bars, period, back)) {
        return std::nullopt;
    }
    const std::vector<Decimal> closes = Closes(Window(bars, back));
    return Out(Smoothed(closes, period, EmaAlpha(period)).back());
}

std::optional<Decimal> Rsi(std::span<const types::Bar> bars, std::size_t period,
                           std::size_t back) {
    // period + 1 bars, written so a huge period cannot wrap.
    if (period == 0 || !Holds(bars, period, back) ||
        bars.size() - back == period) {
        return std::nullopt;
    }
    const auto window = Window(bars, back);
    std::vector<Decimal> gains;
    std::vector<Decimal> losses;
    for (std::size_t i = 1; i < window.size(); ++i) {
        const Decimal change = window[i].close - window[i - 1].close;
        gains.push_back(change.IsNegative() ? Decimal() : change);
        losses.push_back(change.IsNegative() ? -change : Decimal());
    }
    const Decimal alpha = WilderAlpha(period);
    const Decimal gain = Smoothed(gains, period, alpha).back();
    const Decimal loss = Smoothed(losses, period, alpha).back();
    if (gain.IsZero() && loss.IsZero()) {
        return Decimal::FromInt(50);
    }
    // 100 - 100 / (1 + gain / loss), without dividing by a zero loss.
    return Percent(gain, loss);
}

Decimal TrueRange(const types::Bar& bar, const Decimal& prev_close) {
    return std::max({Range(bar), (bar.high - prev_close).Abs(),
                     (bar.low - prev_close).Abs()});
}

std::optional<Decimal> Atr(std::span<const types::Bar> bars, std::size_t period,
                           std::size_t back) {
    if (period == 0 || !Holds(bars, period, back) ||
        bars.size() - back == period) {
        return std::nullopt;
    }
    const std::vector<Decimal> ranges = TrueRanges(Window(bars, back));
    return Out(Smoothed(ranges, period, WilderAlpha(period)).back());
}

std::optional<Decimal> SimpleAtr(std::span<const types::Bar> bars,
                                 std::size_t period, std::size_t back) {
    if (period == 0 || !Holds(bars, period + 1, back)) {
        return std::nullopt;
    }
    const auto window = Window(bars, back).last(period + 1);
    Decimal sum;
    for (std::size_t i = 1; i < window.size(); ++i) {
        sum += TrueRange(window[i], window[i - 1].close);
    }
    return Out(Decimal::Divide(sum, Count(period), Decimal::kMaxScale - 4,
                               Rounding::kNearest));
}

std::optional<Decimal> EfficiencyRatio(std::span<const types::Bar> bars,
                                       std::size_t period, std::size_t back) {
    if (period == 0 || !Holds(bars, period + 1, back)) {
        return std::nullopt;
    }
    const auto window = Window(bars, back).last(period + 1);
    Decimal path;
    for (std::size_t i = 1; i < window.size(); ++i) {
        path += (window[i].close - window[i - 1].close).Abs();
    }
    if (path.IsZero()) {
        return Decimal();
    }
    const Decimal net = (window.back().close - window.front().close).Abs();
    return Decimal::Divide(net, path, kOutScale, Rounding::kNearest);
}

namespace {

// The index of the first bar opening at or after `t`.
std::size_t FirstAtOrAfter(std::span<const types::Bar> bars,
                           types::Timestamp t) {
    return static_cast<std::size_t>(
        std::ranges::lower_bound(bars, t, {}, &types::Bar::open_time) -
        bars.begin());
}

// The index of the bar opening at `t`, if there is one.
std::optional<std::size_t> BarAt(std::span<const types::Bar> bars,
                                 types::Timestamp t) {
    const std::size_t i = FirstAtOrAfter(bars, t);
    if (i == bars.size() || bars[i].open_time != t) {
        return std::nullopt;
    }
    return i;
}

// Places for sigma so that a price times it stays inside Decimal's 18
// digits: 10, fewer for a price with many digits.
int SigmaScale(const Decimal& price) {
    int digits = 0;
    for (auto m = static_cast<u128>(price.Abs().Mantissa()); m >= 1; m /= 10) {
        ++digits;
    }
    return std::clamp(17 - digits, 4, 10);
}

}  // namespace

std::optional<NoiseArea> NoiseAreaOf(std::span<const types::Bar> bars,
                                     const types::MarketHours& hours,
                                     std::size_t days, std::size_t back) {
    if (days == 0 || hours.IsAlwaysOpen() || !Holds(bars, 1, back)) {
        return std::nullopt;
    }
    const auto window = Window(bars, back);
    const auto today = hours.SessionContaining(window.back().open_time);
    if (!today) {
        return std::nullopt;
    }
    const auto offset = window.back().open_time - today->start;
    const auto opening = BarAt(window, today->start);
    if (!opening || window[*opening].open.Sign() <= 0) {
        return std::nullopt;
    }
    const Decimal open = window[*opening].open;

    // The previous session's last close: the newest bar before today's
    // open that is inside a session.
    std::optional<Decimal> previous_close;
    for (std::size_t k = *opening; k-- > 0;) {
        if (hours.SessionContaining(window[k].open_time)) {
            previous_close = window[k].close;
            break;
        }
    }
    if (!previous_close || !(previous_close->Sign() > 0)) {
        return std::nullopt;
    }

    // |close / open - 1| at the same time into each earlier session.
    constexpr int kWork = Decimal::kMaxScale - 6;
    Decimal sum;
    std::size_t used = 0;
    std::size_t before = *opening;  // bars before this index are earlier
    while (used < days) {
        std::optional<types::MarketHours::Session> session;
        std::size_t k = before;
        while (k-- > 0) {
            session = hours.SessionContaining(window[k].open_time);
            if (session) {
                break;
            }
        }
        if (!session) {
            return std::nullopt;  // not enough sessions in the window
        }
        const auto first = BarAt(window, session->start);
        const auto at = BarAt(window, session->start + offset);
        if (first && at && window[*first].open.Sign() > 0) {
            const Decimal move = window[*at].close - window[*first].open;
            sum += Decimal::Divide(move.Abs(), window[*first].open, kWork,
                                   Rounding::kNearest);
            ++used;
        }
        before = FirstAtOrAfter(window, session->start);
    }
    const Decimal sigma =
        Decimal::Divide(sum, Count(days), kWork, Rounding::kNearest);
    const Decimal high = std::max(open, *previous_close);
    const Decimal low = std::min(open, *previous_close);
    const Decimal one = Decimal::FromInt(1);
    const auto band = [&sigma, &one](const Decimal& price, bool up) {
        const Decimal s = sigma.Rescale(SigmaScale(price), Rounding::kNearest);
        return Out(price * (up ? one + s : one - s));
    };
    return NoiseArea{.sigma = Out(sigma),
                     .upper = band(high, true),
                     .lower = band(low, false),
                     .open = open,
                     .previous_close = *previous_close};
}

std::optional<BollingerBands> Bollinger(std::span<const types::Bar> bars,
                                        std::size_t period,
                                        const Decimal& width,
                                        std::size_t back) {
    if (period == 0 || width.IsNegative() || !Holds(bars, period, back)) {
        return std::nullopt;
    }
    const std::vector<Decimal> closes = Closes(Window(bars, back).last(period));
    Decimal sum;
    for (const Decimal& close : closes) {
        sum += close;
    }
    const Decimal mean = Decimal::Divide(sum, Count(period), WorkScale(closes),
                                         Rounding::kNearest);
    Decimal squares;
    for (const Decimal& close : closes) {
        const Decimal deviation = close - mean;
        squares += deviation * deviation;
    }
    // The offset from the unrounded deviation, so the bands are as close as
    // 8 places allow; then upper - middle is exactly the offset.
    const Decimal middle = Out(mean);
    const Decimal deviation = SqrtOfMean(squares, period);
    const Decimal offset = Out(width * deviation);
    return BollingerBands{.middle = middle,
                          .upper = middle + offset,
                          .lower = middle - offset,
                          .deviation = Out(deviation)};
}

std::optional<KeltnerChannels> Keltner(std::span<const types::Bar> bars,
                                       std::size_t ema_period,
                                       std::size_t atr_period,
                                       const Decimal& multiplier,
                                       std::size_t back) {
    // Needs max(ema_period, atr_period + 1) bars, written without wrapping.
    if (ema_period == 0 || atr_period == 0 || multiplier.IsNegative() ||
        !Holds(bars, ema_period, back) || !Holds(bars, atr_period, back) ||
        bars.size() - back == atr_period) {
        return std::nullopt;
    }
    const auto window = Window(bars, back);
    const std::vector<Decimal> closes = Closes(window);
    const std::vector<Decimal> ranges = TrueRanges(window);
    const Decimal ema =
        Smoothed(closes, ema_period, EmaAlpha(ema_period)).back();
    const Decimal atr =
        Smoothed(ranges, atr_period, WilderAlpha(atr_period)).back();
    // Keltner (1960) in Raschke and Connors's EMA/ATR form (1995): the offset
    // comes from the unrounded ATR, as Bollinger's does from the deviation.
    const Decimal middle = Out(ema);
    const Decimal offset = Out(multiplier * atr);
    return KeltnerChannels{.middle = middle,
                           .upper = middle + offset,
                           .lower = middle - offset,
                           .atr = Out(atr)};
}

std::optional<AdxValue> Adx(std::span<const types::Bar> bars,
                            std::size_t period, std::size_t back) {
    // Wilder (1978): period transitions seed +DM, -DM and TR (period + 1
    // bars), and period DX values seed ADX (2 * period bars in all).
    if (period == 0 || !Holds(bars, period, back) ||
        bars.size() - back - period < period) {
        return std::nullopt;
    }
    const auto window = Window(bars, back);
    std::vector<Decimal> ranges;
    std::vector<Decimal> plus_dm;
    std::vector<Decimal> minus_dm;
    ranges.reserve(window.size() - 1);
    plus_dm.reserve(window.size() - 1);
    minus_dm.reserve(window.size() - 1);
    for (std::size_t i = 1; i < window.size(); ++i) {
        const types::Bar& prev = window[i - 1];
        const types::Bar& curr = window[i];
        ranges.push_back(TrueRange(curr, prev.close));
        const Decimal up = curr.high - prev.high;
        const Decimal down = prev.low - curr.low;
        plus_dm.push_back(up > down && up.Sign() > 0 ? up : Decimal());
        minus_dm.push_back(down > up && down.Sign() > 0 ? down : Decimal());
    }
    const Decimal alpha = WilderAlpha(period);
    // One working scale across TR, +DM and -DM keeps 0 <= plus, minus <= atr
    // and rounds +DM and -DM symmetrically when their peak magnitudes differ.
    const int scale =
        std::min({WorkScale(ranges), WorkScale(plus_dm), WorkScale(minus_dm)});
    const std::vector<Decimal> atr = Smoothed(ranges, period, alpha, scale);
    const std::vector<Decimal> plus = Smoothed(plus_dm, period, alpha, scale);
    const std::vector<Decimal> minus = Smoothed(minus_dm, period, alpha, scale);
    // 100 / ATR cancels out of 100 * |+DI - -DI| / (+DI + -DI) whenever ATR
    // is positive; 14 fractional places match WorkScale on [0, 100].
    constexpr int kDxScale = 14;
    std::vector<Decimal> dx;
    dx.reserve(atr.size());
    for (std::size_t i = 0; i < atr.size(); ++i) {
        const Decimal sum = plus[i] + minus[i];
        dx.push_back(
            atr[i].Sign() > 0 && sum.Sign() > 0
                ? RatioPercent((plus[i] - minus[i]).Abs(), sum, kDxScale)
                : Decimal(0, kDxScale));
    }
    const Decimal& last_atr = atr.back();
    const Decimal plus_di =
        last_atr.Sign() > 0 ? RatioPercent(plus.back(), last_atr) : Decimal();
    const Decimal minus_di =
        last_atr.Sign() > 0 ? RatioPercent(minus.back(), last_atr) : Decimal();
    return AdxValue{
        .adx = Out(Smoothed(dx, period, alpha).back()),
        .plus_di = plus_di,
        .minus_di = minus_di,
    };
}

std::optional<SupertrendValue> Supertrend(std::span<const types::Bar> bars,
                                          std::size_t period,
                                          const Decimal& multiplier,
                                          std::size_t back) {
    if (period == 0 || multiplier.IsNegative() || !Holds(bars, period, back) ||
        bars.size() - back == period) {
        return std::nullopt;
    }
    const auto window = Window(bars, back);
    const std::vector<Decimal> atr =
        Smoothed(TrueRanges(window), period, WilderAlpha(period));
    // Seban (2009): atr[k] belongs to window[period + k]. Start bearish at
    // k = 0 unless that close already exceeds the basic upper band.
    Decimal final_upper;
    Decimal final_lower;
    bool bullish = false;
    for (std::size_t k = 0; k < atr.size(); ++k) {
        const types::Bar& bar = window[period + k];
        const Decimal mid = Midpoint(bar.high, bar.low);
        const Decimal offset = multiplier * atr[k];
        const Decimal basic_upper = mid + offset;
        const Decimal basic_lower = mid - offset;
        if (k == 0) {
            final_upper = basic_upper;
            final_lower = basic_lower;
        } else {
            const Decimal& prev_close = window[period + k - 1].close;
            if (basic_upper < final_upper || prev_close > final_upper) {
                final_upper = basic_upper;
            }
            if (basic_lower > final_lower || prev_close < final_lower) {
                final_lower = basic_lower;
            }
        }
        if (bullish) {
            if (bar.close < final_lower) {
                bullish = false;
            }
        } else if (bar.close > final_upper) {
            bullish = true;
        }
    }
    const Decimal upper = Out(final_upper);
    const Decimal lower = Out(final_lower);
    return SupertrendValue{.value = bullish ? lower : upper,
                           .upper = upper,
                           .lower = lower,
                           .bullish = bullish};
}

std::optional<Decimal> Volatility(std::span<const types::Bar> bars,
                                  std::size_t period,
                                  std::size_t periods_per_year,
                                  std::size_t back) {
    // period + 1 bars, written so a huge period cannot wrap.
    if (period < 2 || periods_per_year == 0 || !Holds(bars, period, back) ||
        bars.size() - back == period) {
        return std::nullopt;
    }
    const auto window = Window(bars, back).last(period + 1);
    // In 128-bit integers: returns to 9 places, so a quiet 1-minute bar
    // (half a basis point) keeps five digits, and their squares to 18,
    // annualized before the root, so nothing is rounded away first. Even a
    // 1,000-fold return over 10,000 bars a year of 1-minute periods stays
    // far inside 128 bits.
    constexpr int kPlaces = 9;
    std::vector<i128> returns;
    returns.reserve(period);
    i128 sum = 0;
    for (std::size_t i = 1; i < window.size(); ++i) {
        if (window[i - 1].close.Sign() <= 0 || window[i].close.Sign() <= 0) {
            return std::nullopt;
        }
        const Decimal r = Decimal::Divide(window[i].close, window[i - 1].close,
                                          kPlaces, Rounding::kNearest) -
                          Decimal::FromInt(1);
        i128 m = r.Mantissa();
        for (int s = r.Scale(); s < kPlaces; ++s) {
            m *= 10;
        }
        returns.push_back(m);
        sum += m;
    }
    const auto n = static_cast<i128>(period);
    const i128 mean = sum / n;  // within a billionth
    i128 squares = 0;
    for (const i128 r : returns) {
        squares += (r - mean) * (r - mean);
    }
    // The sample variance, annualized, at 18 places; its root at 9.
    const i128 denominator = n - 1;
    const auto variance = static_cast<u128>(
        (squares * static_cast<i128>(periods_per_year) + denominator / 2) /
        denominator);
    auto root =
        static_cast<u128>(std::sqrt(static_cast<long double>(variance)));
    while (root > 0 && root * root > variance) {
        --root;
    }
    while ((root + 1) * (root + 1) <= variance) {
        ++root;
    }
    if (variance - root * root > root) {  // past (root + 0.5)^2
        ++root;
    }
    if (root > static_cast<u128>(INT64_MAX)) {
        return std::nullopt;  // a volatility past 9 x 10^9: no real series
    }
    return Out(Decimal(static_cast<std::int64_t>(root), kPlaces));
}

std::optional<MacdValue> Macd(std::span<const types::Bar> bars,
                              std::size_t fast, std::size_t slow,
                              std::size_t signal, std::size_t back) {
    // slow + signal - 1 bars, written so huge values cannot wrap.
    if (fast == 0 || signal == 0 || fast >= slow || !Holds(bars, slow, back) ||
        signal - 1 > bars.size() - back - slow) {
        return std::nullopt;
    }
    const std::vector<Decimal> closes = Closes(Window(bars, back));
    const std::vector<Decimal> fast_ema =
        Smoothed(closes, fast, EmaAlpha(fast));
    const std::vector<Decimal> slow_ema =
        Smoothed(closes, slow, EmaAlpha(slow));
    // fast_ema[i + slow - fast] and slow_ema[i] are the same bar's.
    std::vector<Decimal> line;
    line.reserve(slow_ema.size());
    for (std::size_t i = 0; i < slow_ema.size(); ++i) {
        line.push_back(fast_ema[i + slow - fast] - slow_ema[i]);
    }
    const Decimal line_value = Out(line.back());
    const Decimal signal_value =
        Out(Smoothed(line, signal, EmaAlpha(signal)).back());
    return MacdValue{.line = line_value,
                     .signal = signal_value,
                     .histogram = line_value - signal_value};
}

std::optional<VwapBands> SessionVwap(std::span<const types::Bar> bars,
                                     types::Timestamp start,
                                     const Decimal& width, std::size_t back,
                                     std::optional<types::Timestamp> end) {
    if (width.IsNegative() || !Holds(bars, 1, back) || (end && *end <= start)) {
        return std::nullopt;
    }

    constexpr int kWork = Decimal::kMaxScale;
    constexpr auto kMaxI64 =
        static_cast<u128>(std::numeric_limits<std::int64_t>::max());
    const auto window = Window(bars, back);

    // Pass 1: exact total volume at scale 18 in UInt<3> (192-bit) and exact
    // signed sum of v_i * (high_i + low_i + close_i) at scale 36 in UInt<5>
    // (320-bit), with no intermediate / 3 rounding or downshifting heuristics.
    UInt<3> total_v_wide;
    UInt<5> pos_sum;
    UInt<5> neg_sum;
    int v_scale = 0;
    std::size_t traded_count = 0;
    for (const types::Bar& bar : window) {
        if (bar.open_time < start || (end && bar.open_time >= *end)) {
            continue;
        }
        if (bar.volume.IsNegative()) {
            return std::nullopt;
        }
        if (bar.volume.IsZero()) {
            continue;
        }
        ++traded_count;
        v_scale = std::max(v_scale, bar.volume.Scale());
        const u128 v = VolumeAt(bar, kWork);
        total_v_wide.AddU128(v);

        const i128 tp3 = PriceSumAt(bar, kWork);
        if (tp3 > 0) {
            pos_sum.Add(MulUInt(FromU128(v), FromU128(static_cast<u128>(tp3))));
        } else if (tp3 < 0) {
            neg_sum.Add(MulUInt(FromU128(v), FromU128(AbsU128(tp3))));
        }
    }
    if (traded_count == 0 || !total_v_wide.FitsU128()) {
        return std::nullopt;
    }

    const u128 total_v = total_v_wide.ToU128();
    const u128 vol_at_scale =
        total_v / kPow10U[static_cast<std::size_t>(kWork - v_scale)];
    int vol_drop = 0;
    while (vol_drop < v_scale &&
           ScaleDownNearestU(vol_at_scale, vol_drop) > kMaxI64) {
        ++vol_drop;
    }
    const u128 vol_mant = ScaleDownNearestU(vol_at_scale, vol_drop);
    if (vol_mant > kMaxI64) {
        return std::nullopt;
    }
    const Decimal total_volume(static_cast<std::int64_t>(vol_mant),
                               v_scale - vol_drop);

    const bool neg_mid = !AtLeast(pos_sum, neg_sum);
    const UInt<5> abs_sum =
        neg_mid ? SubUInt(neg_sum, pos_sum) : SubUInt(pos_sum, neg_sum);

    // Unrounded middle magnitude at scale 18: floor(abs_sum / (3 * total_v)).
    // Since total_v < (INT64_MAX + 1) * 10^18 < 2^123, 3 * total_v and
    // 9 * total_v both fit strictly under 2^127.
    const auto [mid18_q_wide, mid18_r] = DivRemU128(abs_sum, 3 * total_v);
    const u128 mid18_q = mid18_q_wide.ToU128();
    (void)mid18_r;

    // Pass 2: center 3 * typical_price at mid3_18 = trunc(sum / total_v) with
    // exact remainder r_mid, accumulate M2 = sum(v_i * (tp3_i - mid3_18)^2) in
    // UInt<7> (448-bit), and apply the exact Steiner identity
    // sum(v_i * (tp3_i - mu3)^2) = M2 - r_mid^2 / total_v.
    Decimal unrounded_dev;
    Decimal deviation;
    if (traded_count > 1) {
        const auto [mid3_q_wide, r_mid] = DivRemU128(abs_sum, total_v);
        const u128 mid3_u = mid3_q_wide.ToU128();
        const i128 mid3_18 =
            neg_mid ? -static_cast<i128>(mid3_u) : static_cast<i128>(mid3_u);

        UInt<7> m2;
        for (const types::Bar& bar : window) {
            if (bar.open_time < start || (end && bar.open_time >= *end) ||
                bar.volume.IsZero()) {
                continue;
            }
            const u128 v = VolumeAt(bar, kWork);
            const u128 d = AbsU128(PriceSumAt(bar, kWork) - mid3_18);
            if (d == 0) {
                continue;
            }
            const UInt<4> d_sq = MulUInt(FromU128(d), FromU128(d));
            m2.Add(MulUInt(FromU128(v), d_sq));
        }

        if (!m2.IsZero()) {
            // 4 * (M2 - r_mid^2 / total_v), floored to integer n4: since
            // round_nearest_away(sqrt(X)) == (floor(sqrt(floor(4 * X))) + 1)/2,
            // this yields the exact rounded standard deviation at any scale.
            UInt<7> two_m2 = m2;
            two_m2.Add(m2);
            UInt<7> n4 = two_m2;
            n4.Add(two_m2);

            if (r_mid > 0) {
                const u128 two_r = 2 * r_mid;
                const UInt<4> four_r_sq =
                    MulUInt(FromU128(two_r), FromU128(two_r));
                auto [corr_q, corr_r] = DivRemU128(four_r_sq, total_v);
                if (corr_r > 0) {
                    corr_q.AddU128(1);
                }
                UInt<7> corr_wide;
                corr_wide.Add(corr_q);
                n4 =
                    AtLeast(n4, corr_wide) ? SubUInt(n4, corr_wide) : UInt<7>{};
            }

            const auto [q4_at_18, var_rem] = DivRemU128(n4, 9 * total_v);
            (void)var_rem;

            if (!q4_at_18.IsZero()) {
                constexpr u128 kTwoMaxPlus1 = 2 * kMaxI64 + 1;
                constexpr u128 kMaxQ4 = kTwoMaxPlus1 * kTwoMaxPlus1 - 1;

                const auto root_at = [&](int scale) -> std::optional<Decimal> {
                    const int drop = 2 * (kWork - scale);
                    const auto [q4, rem] = DivRemU128(
                        q4_at_18, kPow10U[static_cast<std::size_t>(drop)]);
                    (void)rem;
                    if (!q4.FitsU128() || q4.ToU128() > kMaxQ4) {
                        return std::nullopt;
                    }
                    const u128 root = (FloorSqrtU128(q4.ToU128()) + 1) >> 1;
                    return Decimal(static_cast<std::int64_t>(root), scale);
                };

                bool fits = false;
                for (int dev_scale = kWork; dev_scale >= 0; --dev_scale) {
                    if (const auto candidate = root_at(dev_scale)) {
                        unrounded_dev = *candidate;
                        const int out_scale = std::min(kOutScale, dev_scale);
                        deviation = dev_scale == out_scale
                                        ? unrounded_dev
                                        : *root_at(out_scale);
                        fits = true;
                        break;
                    }
                }
                if (!fits) {
                    return std::nullopt;
                }
            }
        }
    }

    const u128 raw_off = static_cast<u128>(width.Mantissa()) *
                         static_cast<u128>(unrounded_dev.Mantissa());
    const int raw_off_scale = width.Scale() + unrounded_dev.Scale();

    // Since band_scale <= 8 < 18, `10^(18 - band_scale)` is always even and
    // `0 <= mid18_r / (3 * total_v) < 1` never crosses a half-way boundary.
    const auto mid_at = [&](int scale) -> u128 {
        const u128 divisor = kPow10U[static_cast<std::size_t>(kWork - scale)];
        return mid18_q / divisor + (mid18_q % divisor >= divisor / 2 ? 1 : 0);
    };

    const auto off_at = [&](int scale) -> std::optional<u128> {
        if (scale >= raw_off_scale) {
            if (raw_off == 0) {
                return 0;
            }
            const int up = scale - raw_off_scale;
            if (up >= static_cast<int>(kPow10U.size())) {
                return std::nullopt;
            }
            const u128 factor = kPow10U[static_cast<std::size_t>(up)];
            if (raw_off > kMaxI64 / factor) {
                return std::nullopt;
            }
            return raw_off * factor;
        }
        return ScaleDownNearestU(raw_off, raw_off_scale - scale);
    };

    for (int band_scale = kOutScale; band_scale >= 0; --band_scale) {
        const u128 mid_mag = mid_at(band_scale);
        const auto off_mag = off_at(band_scale);
        if (!off_mag || mid_mag > kMaxI64 || *off_mag > kMaxI64 - mid_mag) {
            continue;
        }
        const auto mid_mant = neg_mid && mid_mag > 0
                                  ? -static_cast<std::int64_t>(mid_mag)
                                  : static_cast<std::int64_t>(mid_mag);
        const Decimal middle(mid_mant, band_scale);
        const Decimal offset(static_cast<std::int64_t>(*off_mag), band_scale);
        return VwapBands{
            .middle = middle,
            .upper = middle + offset,
            .lower = middle - offset,
            .deviation = deviation,
            .volume = total_volume,
        };
    }
    return std::nullopt;
}

}  // namespace kestrel::strategy
