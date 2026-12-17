#include "kestrel/strategy/patterns.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

#include "test_helpers.hpp"

namespace kestrel::strategy {
namespace {

using kestrel::testing::D;

// A bar from its high, low and close (open = close).
types::Bar B(const char* high, const char* low, const char* close = nullptr) {
    types::Bar bar;
    bar.high = D(high);
    bar.low = D(low);
    bar.open = bar.close = D(close ? close : low);
    return bar;
}

TEST(Patterns, Range) { EXPECT_EQ(Range(B("12.5", "10")), D("2.5")); }

TEST(Patterns, NarrowRange) {
    // Ranges 4, 3, 5, 2: the last is narrower than each of the three before.
    const std::vector<types::Bar> nr4 = {B("14", "10"), B("13", "10"),
                                         B("15", "10"), B("12", "10")};
    EXPECT_TRUE(IsNarrowRange(nr4, 4));
    EXPECT_TRUE(IsNarrowRange(nr4, 2));
    // Only the newest n bars count: an earlier, narrower bar does not matter.
    std::vector<types::Bar> longer = {B("11", "10")};
    longer.insert(longer.end(), nr4.begin(), nr4.end());
    EXPECT_TRUE(IsNarrowRange(longer, 4));
    EXPECT_FALSE(IsNarrowRange(longer, 5));
    // An equal range is not narrower.
    const std::vector<types::Bar> tie = {B("14", "10"), B("12", "10"),
                                         B("15", "10"), B("12", "10")};
    EXPECT_FALSE(IsNarrowRange(tie, 4));
    // Too few bars, or n < 2.
    EXPECT_FALSE(IsNarrowRange(nr4, 5));
    EXPECT_FALSE(IsNarrowRange(nr4, 1));
    EXPECT_FALSE(IsNarrowRange({}, 4));
}

TEST(Patterns, InsideBar) {
    EXPECT_TRUE(IsInsideBar(std::vector{B("15", "10"), B("14", "11")}));
    // Touching the previous high or low still counts as inside.
    EXPECT_TRUE(IsInsideBar(std::vector{B("15", "10"), B("15", "10")}));
    EXPECT_FALSE(IsInsideBar(std::vector{B("15", "10"), B("16", "11")}));
    EXPECT_FALSE(IsInsideBar(std::vector{B("15", "10"), B("14", "9")}));
    EXPECT_FALSE(IsInsideBar(std::vector{B("15", "10")}));
}

TEST(Patterns, RangeOfTheNewestBars) {
    const std::vector<types::Bar> bars = {B("30", "1"), B("15", "10"),
                                          B("18", "12"), B("14", "9")};
    const auto range = RangeOf(bars, 3);  // not the first bar's 30 and 1
    ASSERT_TRUE(range);
    EXPECT_EQ(range->high, D("18"));
    EXPECT_EQ(range->low, D("9"));
    EXPECT_EQ(range->Height(), D("9"));
    EXPECT_FALSE(RangeOf(bars, 5));
    EXPECT_FALSE(RangeOf(bars, 0));
}

// High 20, low 10, a zone of 0.1: touches come at 19 and above, and at 11
// and below; the middle is 15.
std::vector<types::Bar> Rect() {
    return {B("20", "15"),     // top 1
            B("19.5", "14"),   // still top 1: the same run
            B("16", "10"),     // bottom 1
            B("18", "12"),     // neither
            B("19", "13"),     // top 2 (exactly at the zone)
            B("15", "11"),     // bottom 2
            B("17", "12"),     // neither
            B("19.2", "16")};  // top 3
}

TEST(Patterns, RectangleCountsSeparateTouchesOfEachBound) {
    const auto rect = RectangleOf(Rect(), 8, D("0.1"));
    ASSERT_TRUE(rect.has_value());
    EXPECT_EQ(rect->range.high, D("20"));
    EXPECT_EQ(rect->range.low, D("10"));
    EXPECT_EQ(rect->top_touches, 3u);
    EXPECT_EQ(rect->bottom_touches, 2u);
    EXPECT_FALSE(rect->shortfall_up);  // nothing after the last top touch
    // A narrower zone (19.5 and 10.5) counts fewer touches.
    const auto narrow = RectangleOf(Rect(), 8, D("0.05"));
    ASSERT_TRUE(narrow.has_value());
    EXPECT_EQ(narrow->top_touches, 1u);
    EXPECT_EQ(narrow->bottom_touches, 1u);
    // Only the newest n bars: without the first, the high is 19.5.
    const auto newer = RectangleOf(Rect(), 7, D("0.1"));
    ASSERT_TRUE(newer.has_value());
    EXPECT_EQ(newer->range.high, D("19.5"));
}

TEST(Patterns, RectangleShortfall) {
    auto bars = Rect();
    bars.push_back(B("17", "14.5"));  // below the middle, short of the bottom
    auto rect = RectangleOf(bars, 9, D("0.1"));
    ASSERT_TRUE(rect.has_value());
    EXPECT_TRUE(rect->shortfall_up);
    bars.back() = B("18", "15.5");  // not down to the middle
    EXPECT_FALSE(RectangleOf(bars, 9, D("0.1"))->shortfall_up);
    bars.back() = B("16", "11");  // down to the bottom: a touch, no shortfall
    rect = RectangleOf(bars, 9, D("0.1"));
    EXPECT_FALSE(rect->shortfall_up);
    EXPECT_EQ(rect->bottom_touches, 3u);
}

TEST(Patterns, RectangleNeedsBarsAndHeight) {
    EXPECT_FALSE(RectangleOf(Rect(), 9, D("0.1")).has_value());
    EXPECT_FALSE(RectangleOf(Rect(), 0, D("0.1")).has_value());
    const std::vector<types::Bar> flat = {B("10", "10"), B("10", "10")};
    EXPECT_FALSE(RectangleOf(flat, 2, D("0.1")).has_value());
}

// Three bars of range 1 (lows 11), then a wide bar to a new low of 9 that
// closes near it (9.2), then a wide bar closing in its upper half (10.5).
std::vector<types::Bar> Pipe() {
    return {B("12", "11", "11.5"), B("12", "11", "11.5"), B("12", "11", "11.5"),
            B("11.5", "9", "9.2"), B("11", "9.1", "10.5")};
}

TEST(Patterns, PipeBottom) {
    const auto pipe = PipeBottomOf(Pipe(), 3);
    ASSERT_TRUE(pipe.has_value());
    EXPECT_EQ(pipe->range.high, D("11.5"));
    EXPECT_EQ(pipe->range.low, D("9"));
    EXPECT_EQ(pipe->breakout, D("11"));  // the second bar's high
    // A shorter look back still sees the decline.
    EXPECT_TRUE(PipeBottomOf(Pipe(), 1).has_value());
}

TEST(Patterns, PipeBottomNeedsEachPart) {
    auto bars = Pipe();
    bars[3] = B("11.5", "9", "10");  // the first closes mid-bar
    EXPECT_FALSE(PipeBottomOf(bars, 3).has_value());
    bars = Pipe();
    bars[4] = B("11", "9.1", "9.5");  // the second closes in its lower half
    EXPECT_FALSE(PipeBottomOf(bars, 3).has_value());
    bars = Pipe();
    bars[4] = B("9.6", "9.1", "9.5");  // the second no wider than average
    EXPECT_FALSE(PipeBottomOf(bars, 3).has_value());
    bars = Pipe();
    bars[1] = B("12", "8.9", "11.5");  // an earlier low below: no new low
    EXPECT_FALSE(PipeBottomOf(bars, 3).has_value());
    // Too few bars, or no look back.
    EXPECT_FALSE(PipeBottomOf(Pipe(), 4).has_value());
    EXPECT_FALSE(PipeBottomOf(Pipe(), 0).has_value());
}

// A range of 4 bars (high 12, low 10), two bars closing below 10 (lows 9.5 and
// 9.4), then a close back above it.
std::vector<types::Bar> Failed() {
    return {B("12", "10", "11"),     B("12", "10", "11"),
            B("12", "10", "11"),     B("12", "10", "11"),
            B("10.5", "9.5", "9.6"), B("10.2", "9.4", "9.8"),
            B("10.6", "9.9", "10.4")};
}

TEST(Patterns, FailedBreakdown) {
    const auto failed = FailedBreakdownOf(Failed(), 4, 2);
    ASSERT_TRUE(failed.has_value());
    EXPECT_EQ(failed->range.high, D("12"));
    EXPECT_EQ(failed->range.low, D("10"));
    EXPECT_EQ(failed->false_low, D("9.4"));
    EXPECT_EQ(failed->reclaim_high, D("10.6"));
    // A break one bar long, after a bar still inside, counts too.
    auto bars = Failed();
    bars[4] = B("11", "10.5", "11");
    const auto short_break = FailedBreakdownOf(bars, 4, 2);
    ASSERT_TRUE(short_break.has_value());
    EXPECT_EQ(short_break->false_low, D("9.4"));
}

TEST(Patterns, FailedBreakdownNeedsACloseBelowThenAbove) {
    auto bars = Failed();
    bars[6] = B("10.1", "9.7", "9.9");  // still below: no reclaim yet
    EXPECT_FALSE(FailedBreakdownOf(bars, 4, 2).has_value());
    bars = Failed();
    bars[5] = B("10.4", "9.6", "10.1");  // back inside a bar earlier
    EXPECT_FALSE(FailedBreakdownOf(bars, 4, 2).has_value());
    bars = Failed();
    bars[4] = B("10.5", "9.5", "10.2");  // lows below, closes above: no
    bars[5] = B("10.4", "9.4", "10.1");  // break by close
    EXPECT_FALSE(FailedBreakdownOf(bars, 4, 2).has_value());
    // Too few bars, or n or within of zero.
    EXPECT_FALSE(FailedBreakdownOf(Failed(), 5, 2).has_value());
    EXPECT_FALSE(FailedBreakdownOf(Failed(), 0, 2).has_value());
    EXPECT_FALSE(FailedBreakdownOf(Failed(), 4, 0).has_value());
    // A break longer than `within`: its first bar (low 9.5) falls in the
    // range, whose low the bar before the newest (close 9.8) is not below.
    EXPECT_FALSE(FailedBreakdownOf(Failed(), 4, 1).has_value());
}

TEST(Patterns, FairValueGap) {
    // First bar high 12 (low 10), middle bar 11..15, third bar low 13 (high
    // 16).
    const std::vector<types::Bar> bars = {B("20", "5"), B("12", "10", "11"),
                                          B("15", "11", "14.5"),
                                          B("16", "13", "15.5")};
    const auto fvg = FairValueGapOf(bars);
    ASSERT_TRUE(fvg.has_value());
    EXPECT_EQ(fvg->gap.high, D("13"));
    EXPECT_EQ(fvg->gap.low, D("12"));
    EXPECT_EQ(fvg->gap.Height(), D("1"));
    EXPECT_EQ(fvg->range.high, D("16"));  // not the earlier bar's 20 and 5
    EXPECT_EQ(fvg->range.low, D("10"));
    EXPECT_EQ(fvg->range.Height(), D("6"));
    // Minimum gap threshold.
    EXPECT_TRUE(FairValueGapOf(bars, D("1")).has_value());
    EXPECT_FALSE(FairValueGapOf(bars, D("1.01")).has_value());
    EXPECT_FALSE(FairValueGapOf(bars, D("-0.1")).has_value());
    // Mirrored bars (as Breakout negates a bearish FVG: first 15..13, middle
    // 14..9.5, third 12..9, leaving a bearish gap 12..13).
    const std::vector<types::Bar> mirrored = {B("-13", "-15"), B("-9.5", "-14"),
                                              B("-9", "-12")};
    const auto short_fvg = FairValueGapOf(mirrored);
    ASSERT_TRUE(short_fvg.has_value());
    EXPECT_EQ(short_fvg->gap.high, D("-12"));
    EXPECT_EQ(short_fvg->gap.low, D("-13"));
    EXPECT_EQ(short_fvg->range.high, D("-9"));
    EXPECT_EQ(short_fvg->range.low, D("-15"));
}

TEST(Patterns, FairValueGapNeedsAGap) {
    // Touching wicks (third low == first high) or overlapping wicks: no gap.
    EXPECT_FALSE(
        FairValueGapOf(std::vector{B("12", "10"), B("15", "11"), B("16", "12")})
            .has_value());
    EXPECT_FALSE(FairValueGapOf(
                     std::vector{B("12", "10"), B("15", "11"), B("16", "11.5")})
                     .has_value());
    // Fewer than 3 bars.
    EXPECT_FALSE(
        FairValueGapOf(std::vector{B("12", "10"), B("16", "13")}).has_value());
    EXPECT_FALSE(FairValueGapOf({}).has_value());
}

TEST(Patterns, SwingPoints) {
    // Lows 12, 10, 11, 13, 12, 10.2, 11; highs 14, 12, 13, 15, 14, 11.5, 12.5.
    const std::vector<types::Bar> bars = {
        B("14", "12"), B("12", "10"),     B("13", "11"),  B("15", "13"),
        B("14", "12"), B("11.5", "10.2"), B("12.5", "11")};
    const auto swings = SwingPoints(bars, 1);
    ASSERT_EQ(swings.size(), 3u);
    EXPECT_EQ(swings[0].index, 1u);  // the low of 10
    EXPECT_FALSE(swings[0].high);
    EXPECT_EQ(swings[1].index, 3u);  // the high of 15
    EXPECT_TRUE(swings[1].high);
    EXPECT_EQ(swings[2].index, 5u);  // the low of 10.2
    EXPECT_EQ(swings[2].price, D("10.2"));
    // With two bars a side, only the high of 15 is beaten on both.
    const auto wider = SwingPoints(bars, 2);
    ASSERT_EQ(wider.size(), 1u);
    EXPECT_EQ(wider[0].index, 3u);
    // Equal lows count once, at the first.
    const std::vector<types::Bar> flat = {B("12", "11"), B("12", "10"),
                                          B("12", "10"), B("12", "11")};
    const auto once = SwingPoints(flat, 1);
    ASSERT_EQ(once.size(), 1u);
    EXPECT_EQ(once[0].index, 1u);
    EXPECT_TRUE(SwingPoints(bars, 0).empty());
    EXPECT_TRUE(SwingPoints(bars, 4).empty());  // too few bars
}

// Two swing lows (10, then 10.2) with a peak of 15 between them, and the
// price since still under 15 and above the lows. With a zone of 0.1 the
// height is 5, so the lows may be 0.5 apart.
std::vector<types::Bar> DoubleBottom() {
    return {B("14", "12"),   B("12", "10"),          B("13", "11"),
            B("15", "13"),   B("14", "12"),          B("11.5", "10.2"),
            B("12.5", "11"), B("13", "11.5", "12.8")};
}

TEST(Patterns, DoubleBottom) {
    const auto bottom = MultipleBottomOf(DoubleBottom(), 8, 2, 1, D("0.1"));
    ASSERT_TRUE(bottom.has_value());
    EXPECT_EQ(bottom->range.high, D("15"));  // the neckline
    EXPECT_EQ(bottom->range.low, D("10"));
    EXPECT_FALSE(MultipleBottomOf(DoubleBottom(), 8, 3, 1, D("0.1")));
}

TEST(Patterns, DoubleBottomNeedsEachPart) {
    auto bars = DoubleBottom();
    bars[5] = B("11.5", "11");  // lows 1 apart, more than 0.5
    EXPECT_FALSE(MultipleBottomOf(bars, 8, 2, 1, D("0.1")).has_value());
    bars = DoubleBottom();
    bars[7] = B("15.5", "11.5");  // already above the neckline
    EXPECT_FALSE(MultipleBottomOf(bars, 8, 2, 1, D("0.1")).has_value());
    bars = DoubleBottom();
    bars[7] = B("11", "9.4");  // under the lows by more than 0.5: failed
    EXPECT_FALSE(MultipleBottomOf(bars, 8, 2, 1, D("0.1")).has_value());
    // The first low outside the window: one low only.
    EXPECT_FALSE(MultipleBottomOf(DoubleBottom(), 6, 2, 1, D("0.1")));
    EXPECT_FALSE(MultipleBottomOf(DoubleBottom(), 9, 2, 1, D("0.1")));
    EXPECT_FALSE(MultipleBottomOf(DoubleBottom(), 8, 1, 1, D("0.1")));
}

TEST(Patterns, TheNecklineIsBetweenTheLows) {
    // A wide bar into the first low (high 20): the neckline is the rally
    // between the lows, 13, not that bar's high.
    const std::vector<types::Bar> bars = {
        B("21", "12"), B("20", "10"),     B("12", "11"), B("13", "11.5"),
        B("12", "11"), B("11.5", "10.1"), B("12", "11")};
    const auto bottom = MultipleBottomOf(bars, 7, 2, 1, D("0.1"));
    ASSERT_TRUE(bottom.has_value());
    EXPECT_EQ(bottom->range.high, D("13"));
    EXPECT_EQ(bottom->range.low, D("10"));
}

TEST(Patterns, DoubleBottomLowsNeedAPeakBetween) {
    // Two swing lows (10, 10.1) with highs only falling between them: no
    // swing high, so no pattern.
    const std::vector<types::Bar> bars = {B("14", "12"),     B("12", "10"),
                                          B("11.8", "10.5"), B("11.6", "10.4"),
                                          B("11.5", "10.1"), B("12", "11")};
    EXPECT_FALSE(MultipleBottomOf(bars, 6, 2, 1, D("0.1")).has_value());
}

TEST(Patterns, DoubleBottomAllowsADipInsideTheZone) {
    // Down to 9.7 after the second low: below 10 but above the failure
    // floor of 9.5; the low stays 10 until the dip is itself a swing.
    auto bars = DoubleBottom();
    bars[7] = B("12", "9.7", "11.5");
    const auto bottom = MultipleBottomOf(bars, 8, 2, 1, D("0.1"));
    ASSERT_TRUE(bottom.has_value());
    EXPECT_EQ(bottom->range.low, D("10"));
}

TEST(Patterns, DoubleBottomWithWiderSwings) {
    // DoubleBottom with each bar twice: at a strength of 2 the lows are the
    // first of each pair, and the peak of 15 the first of its pair.
    std::vector<types::Bar> bars;
    for (const types::Bar& bar : DoubleBottom()) {
        bars.push_back(bar);
        bars.push_back(bar);
    }
    const auto bottom = MultipleBottomOf(bars, 16, 2, 2, D("0.1"));
    ASSERT_TRUE(bottom.has_value());
    EXPECT_EQ(bottom->range.high, D("15"));
    EXPECT_EQ(bottom->range.low, D("10"));
}

TEST(Patterns, MultipleBottomBars) {
    EXPECT_EQ(MultipleBottomBars(2, 1), 5u);  // low, high, low and a side each
    EXPECT_EQ(MultipleBottomBars(2, 2), 8u);
    EXPECT_EQ(MultipleBottomBars(3, 2), 11u);
}

TEST(Patterns, TripleBottom) {
    // Lows of 10, 10.1 and 10.2 with peaks of 14 and 15 between.
    const std::vector<types::Bar> bars = {
        B("13", "12"), B("12", "10"),   B("14", "11"), B("12", "10.1"),
        B("15", "11"), B("12", "10.2"), B("13", "11")};
    const auto triple = MultipleBottomOf(bars, 7, 3, 1, D("0.1"));
    ASSERT_TRUE(triple.has_value());
    EXPECT_EQ(triple->range.high, D("15"));  // the higher of the peaks
    EXPECT_EQ(triple->range.low, D("10"));
    // As a double bottom, the newest two lows and the peak of 15 between.
    const auto twice = MultipleBottomOf(bars, 7, 2, 1, D("0.1"));
    ASSERT_TRUE(twice.has_value());
    EXPECT_EQ(twice->range.low, D("10.1"));
}

TEST(Patterns, OpeningRange) {
    // Bars at minutes 0, 5, ..., 25; the session opens at minute 10.
    std::vector<types::Bar> bars = {B("20", "1"),  B("21", "2"), B("12", "10"),
                                    B("13", "11"), B("14", "9"), B("15", "12")};
    for (std::size_t i = 0; i < bars.size(); ++i) {
        bars[i].open_time = types::FromEpochSeconds(static_cast<int>(i) * 300);
    }
    const auto open = types::FromEpochSeconds(600);
    const std::span<const types::Bar> all(bars);
    // On the third bar from the open, the range of those three only.
    const auto range = OpeningRangeOf(all.first(5), 3, open);
    ASSERT_TRUE(range);
    EXPECT_EQ(range->high, D("14"));
    EXPECT_EQ(range->low, D("9"));
    // Before it and after it, none: once a session.
    EXPECT_FALSE(OpeningRangeOf(all.first(4), 3, open));
    EXPECT_FALSE(OpeningRangeOf(all, 3, open));
    // One bar: the first bar from the open.
    EXPECT_TRUE(OpeningRangeOf(all.first(3), 1, open));
    // The bar before the open is needed to tell, and n must be positive.
    EXPECT_FALSE(OpeningRangeOf(all.subspan(2, 3), 3, open));
    EXPECT_FALSE(OpeningRangeOf(all.first(5), 0, open));
}

// Swing lows of 10 (the left shoulder), 8 (the head) and 10.2 (the right),
// with peaks of 15 between: a flat neckline at 15, a height of 7, so the
// zone of 0.1 is 0.7.
std::vector<types::Bar> HeadShoulders() {
    return {B("14", "12"),   B("12", "10"), B("13", "11"),
            B("15", "13"),   B("13", "11"), B("11", "8"),
            B("13", "10"),   B("15", "12"), B("13", "11"),
            B("12", "10.2"), B("13", "11"), B("14", "12.5", "13.5")};
}

TEST(Patterns, InverseHeadShoulders) {
    const auto hs = InverseHeadShouldersOf(HeadShoulders(), 12, 1, D("0.1"));
    ASSERT_TRUE(hs.has_value());
    EXPECT_EQ(hs->range.high, D("15"));
    EXPECT_EQ(hs->range.low, D("8"));
    EXPECT_EQ(hs->breakout, D("15"));
    // A double bottom of the head and the right shoulder does not hold: they
    // are 2.2 apart.
    EXPECT_FALSE(MultipleBottomOf(HeadShoulders(), 12, 2, 1, D("0.1")));
}

TEST(Patterns, InverseHeadShouldersWithASlopingNeckline) {
    // The second peak 14: the neckline falls 0.25 a bar, 14.5 at the head
    // (a height of 6.5) and 12.75 at the bar after the newest, under the
    // newest bar's high of 12.9, which is the level instead.
    auto bars = HeadShoulders();
    bars[7] = B("14", "12");
    bars[11] = B("12.9", "12.5", "12.8");
    const auto hs = InverseHeadShouldersOf(bars, 12, 1, D("0.1"));
    ASSERT_TRUE(hs.has_value());
    EXPECT_EQ(hs->range.high, D("14.5"));
    EXPECT_EQ(hs->range.low, D("8"));
    EXPECT_EQ(hs->breakout, D("12.9"));
    bars[11] = B("12.7", "12.5", "12.6");
    EXPECT_EQ(InverseHeadShouldersOf(bars, 12, 1, D("0.1"))->breakout,
              D("12.75"));
    // A newest bar's high of 13.1 is above the line there (13): broken.
    bars[11] = B("13.1", "12.5", "13");
    EXPECT_FALSE(InverseHeadShouldersOf(bars, 12, 1, D("0.1")).has_value());
}

TEST(Patterns, InverseHeadShouldersWithARisingNeckline) {
    // The first peak 14 and the second 15.01: the neckline rises 0.2525 a
    // bar, 14.505 at the head and 16.2725 at the bar after the newest.
    auto bars = HeadShoulders();
    bars[3] = B("14", "13");
    bars[7] = B("15.01", "12");
    const auto hs = InverseHeadShouldersOf(bars, 12, 1, D("0.1"));
    ASSERT_TRUE(hs.has_value());
    EXPECT_EQ(hs->range.high, D("14.505"));
    EXPECT_EQ(hs->breakout, D("16.2725"));
    // A rally into the second peak above the chord (14.7575 at the sixth)
    // is part of the pattern, not a break.
    bars[6] = B("14.9", "10");
    EXPECT_TRUE(InverseHeadShouldersOf(bars, 12, 1, D("0.1")).has_value());
    // After the right shoulder, a bar above the line is (15.7675 at the
    // tenth).
    bars[10] = B("15.8", "11");
    EXPECT_FALSE(InverseHeadShouldersOf(bars, 12, 1, D("0.1")).has_value());
}

TEST(Patterns, InverseHeadShouldersNeedsEachPart) {
    auto bars = HeadShoulders();
    bars[9] = B("12", "8.5");  // the right shoulder 0.5 over the head: < 0.7
    EXPECT_FALSE(InverseHeadShouldersOf(bars, 12, 1, D("0.1")).has_value());
    bars[9] = B("12", "8.75");  // 0.75 over it
    EXPECT_TRUE(InverseHeadShouldersOf(bars, 12, 1, D("0.1")).has_value());
    bars = HeadShoulders();
    bars[1] = B("12", "8.5");  // the left shoulder 0.5 over the head
    EXPECT_FALSE(InverseHeadShouldersOf(bars, 12, 1, D("0.1")).has_value());
    bars = HeadShoulders();
    // A left shoulder of 12, 3 under the neckline: less than half of 7.
    bars[0] = B("14", "12.5");
    bars[1] = B("13", "12");
    bars[2] = B("13.5", "12.5");
    EXPECT_FALSE(InverseHeadShouldersOf(bars, 12, 1, D("0.1")).has_value());
    bars = HeadShoulders();
    bars[11] = B("15.5", "12.5");  // already above the neckline
    EXPECT_FALSE(InverseHeadShouldersOf(bars, 12, 1, D("0.1")).has_value());
    bars = HeadShoulders();
    bars[11] = B("11", "9.4");  // under the right shoulder by more than 0.7
    EXPECT_FALSE(InverseHeadShouldersOf(bars, 12, 1, D("0.1")).has_value());
    bars[11] = B("11", "9.6");  // a dip inside the zone
    EXPECT_TRUE(InverseHeadShouldersOf(bars, 12, 1, D("0.1")).has_value());
    bars = HeadShoulders();
    // A right shoulder of 12, 3 under the neckline: less than half of 7.
    bars[8] = B("13.5", "12.5");
    bars[9] = B("13", "12");
    bars[10] = B("13.5", "12.5");
    EXPECT_FALSE(InverseHeadShouldersOf(bars, 12, 1, D("0.1")).has_value());
    // The left shoulder outside the window: two lows only.
    EXPECT_FALSE(InverseHeadShouldersOf(HeadShoulders(), 8, 1, D("0.1")));
    EXPECT_FALSE(InverseHeadShouldersOf(HeadShoulders(), 13, 1, D("0.1")));
    EXPECT_FALSE(InverseHeadShouldersOf(HeadShoulders(), 0, 1, D("0.1")));
}

// Swing highs of 15, 14.9 and 15, and rising swing lows of 10, 11.5 and
// 12.5 between them.
std::vector<types::Bar> Ascending() {
    return {B("13", "11"),   B("15", "13"),     B("13", "10"),
            B("14.9", "12"), B("13.5", "11.5"), B("15", "13"),
            B("14", "12.5"), B("14.5", "13"),   B("14.6", "13.5", "14.2")};
}

TEST(Patterns, AscendingTriangle) {
    // The newest two of each: highs 14.9 and 15, lows 11.5 and 12.5; a height
    // of 3.5, so the highs may be 0.35 apart.
    const auto two =
        TriangleOf(Ascending(), 9, TriangleKind::kAscending, 2, 1, D("0.1"));
    ASSERT_TRUE(two.has_value());
    EXPECT_EQ(two->range.high, D("15"));
    EXPECT_EQ(two->range.low, D("11.5"));
    EXPECT_EQ(two->breakout, D("15"));
    EXPECT_EQ(two->last_low, D("12.5"));
    const auto three =
        TriangleOf(Ascending(), 9, TriangleKind::kAscending, 3, 1, D("0.1"));
    ASSERT_TRUE(three.has_value());
    EXPECT_EQ(three->range.low, D("10"));
    // The highs are flat, not falling: no symmetrical triangle.
    EXPECT_FALSE(
        TriangleOf(Ascending(), 9, TriangleKind::kSymmetrical, 2, 1, D("0.1")));
}

TEST(Patterns, AscendingTriangleNeedsEachPart) {
    const auto of = [](const std::vector<types::Bar>& bars) {
        return TriangleOf(bars, 9, TriangleKind::kAscending, 2, 1, D("0.1"))
            .has_value();
    };
    auto bars = Ascending();
    bars[3] = B("14.5", "12");  // highs 0.5 apart: not flat
    EXPECT_FALSE(of(bars));
    bars[3] = B("14.7", "12");  // 0.3 apart
    EXPECT_TRUE(of(bars));
    bars = Ascending();
    bars[6] = B("14", "11.4");  // the lows fall
    EXPECT_FALSE(of(bars));
    bars = Ascending();
    bars[8] = B("15.2", "13.5");  // already above the resistance
    EXPECT_FALSE(of(bars));
    bars = Ascending();
    bars[8] = B("14.6", "12.1");  // under the last low by more than 0.35
    EXPECT_FALSE(of(bars));
    bars[8] = B("14.6", "12.2");
    EXPECT_TRUE(of(bars));
    EXPECT_FALSE(
        TriangleOf(Ascending(), 9, TriangleKind::kAscending, 1, 1, D("0.1")));
    EXPECT_FALSE(
        TriangleOf(Ascending(), 9, TriangleKind::kAscending, 4, 1, D("0.1")));
    EXPECT_FALSE(
        TriangleOf(Ascending(), 10, TriangleKind::kAscending, 2, 1, D("0.1")));
    // Only the newest four bars: one low.
    EXPECT_FALSE(
        TriangleOf(Ascending(), 4, TriangleKind::kAscending, 2, 1, D("0.1")));
}

// Swing highs falling 0.1 a bar (16, 15.8, 15.6) and swing lows rising 0.25
// a bar (10, 10.5, 11).
std::vector<types::Bar> Symmetrical() {
    return {B("14", "12"),   B("16", "13"),   B("13", "10"),
            B("15.8", "12"), B("13", "10.5"), B("15.6", "12.5"),
            B("14", "11"),   B("14.5", "12"), B("14.8", "12.5", "14.5")};
}

TEST(Patterns, SymmetricalTriangle) {
    const auto two = TriangleOf(Symmetrical(), 9, TriangleKind::kSymmetrical, 2,
                                1, D("0.1"));
    ASSERT_TRUE(two.has_value());
    EXPECT_EQ(two->range.high, D("15.8"));
    EXPECT_EQ(two->range.low, D("10.5"));
    EXPECT_EQ(two->breakout, D("15.2"));  // the line at the next bar
    EXPECT_EQ(two->last_low, D("11"));
    const auto three = TriangleOf(Symmetrical(), 9, TriangleKind::kSymmetrical,
                                  3, 1, D("0.1"));
    ASSERT_TRUE(three.has_value());
    EXPECT_EQ(three->range.high, D("16"));
    EXPECT_EQ(three->range.low, D("10"));
    EXPECT_EQ(three->breakout, D("15.2"));
}

TEST(Patterns, SymmetricalTriangleFitsALineThroughTheHighs) {
    // Highs of 16, 15.9 and 15.6 at bars 1, 3 and 5: the least-squares line
    // falls 0.1 a bar from a mean of 15.8333..., 15.23333333 at bar 9.
    auto bars = Symmetrical();
    bars[3] = B("15.9", "12");
    const auto fitted =
        TriangleOf(bars, 9, TriangleKind::kSymmetrical, 3, 1, D("0.1"));
    ASSERT_TRUE(fitted.has_value());
    EXPECT_EQ(fitted->breakout, D("15.23333333"));
    // A newest bar's high between the line there (15.33333333) and at the
    // next bar is the level instead.
    bars[8] = B("15.3", "12.5");
    EXPECT_EQ(TriangleOf(bars, 9, TriangleKind::kSymmetrical, 3, 1, D("0.1"))
                  ->breakout,
              D("15.3"));
    bars[8] = B("15.4", "12.5");  // above it: broken out
    EXPECT_FALSE(
        TriangleOf(bars, 9, TriangleKind::kSymmetrical, 3, 1, D("0.1")));
}

TEST(Patterns, SymmetricalTriangleNeedsEachPart) {
    const auto of = [](const std::vector<types::Bar>& bars) {
        return TriangleOf(bars, 9, TriangleKind::kSymmetrical, 2, 1, D("0.1"))
            .has_value();
    };
    auto bars = Symmetrical();
    bars[5] = B("15.8", "12.5");  // the highs flat, not falling
    EXPECT_FALSE(of(bars));
    bars = Symmetrical();
    // Lows rising 0.95 a bar from 10.5: 15.25 at the next bar, past the
    // highs' 15.2 there. The lines have met.
    bars[6] = B("14", "12.4");
    bars[7] = B("14.5", "12.6");
    bars[8] = B("14.8", "12.8");
    EXPECT_FALSE(of(bars));
    bars[6] = B("14", "12.2");  // 14.75 there
    EXPECT_TRUE(of(bars));
    bars = Symmetrical();
    bars[8] = B("15.4", "12.5");  // above the line (15.3) at the newest bar
    EXPECT_FALSE(of(bars));
    // The bar after the last high (15.6) is under it but above the line
    // (15.5): part of the swing, not a break.
    bars = Symmetrical();
    bars[6] = B("15.55", "11");
    EXPECT_TRUE(of(bars));
    bars[7] = B("15.45", "12");  // the line is 15.4 here
    EXPECT_FALSE(of(bars));
}

TEST(Patterns, ATrianglesHighsAndLowsOverlap) {
    // Flat highs at bars 1 and 3, then rising lows at 5 and 7: a top and a
    // decline, not a triangle.
    const std::vector<types::Bar> bars = {
        B("13", "12"),      B("15", "12.5"),   B("14", "12.6"),
        B("14.95", "12.7"), B("14", "12"),     B("13.5", "11"),
        B("13.4", "11.5"),  B("13.3", "11.3"), B("13.2", "11.6")};
    EXPECT_FALSE(TriangleOf(bars, 9, TriangleKind::kAscending, 2, 1, D("0.1")));
}

TEST(Patterns, TriangleBars) {
    EXPECT_EQ(TriangleBars(2, 1), 6u);
    EXPECT_EQ(TriangleBars(2, 2), 9u);
}

// Rims of 15 and 15.1 around a rounded cup down to 10 (a depth of 5.1, so
// the zone of 0.1 is 0.51), then a two-bar handle down to 13.6.
std::vector<types::Bar> CupHandle() {
    return {B("12", "10"),     B("15", "13"),     B("14", "12"),
            B("13", "11"),     B("12", "10.2"),   B("11.8", "10"),
            B("12", "10.1"),   B("13", "11"),     B("14", "12"),
            B("15.1", "13.5"), B("14.5", "13.6"), B("14.8", "14", "14.5")};
}

TEST(Patterns, CupHandle) {
    const auto cup = CupHandleOf(CupHandle(), 12, 1, D("0.1"));
    ASSERT_TRUE(cup.has_value());
    EXPECT_EQ(cup->range.high, D("15.1"));
    EXPECT_EQ(cup->range.low, D("10"));
    EXPECT_EQ(cup->handle_low, D("13.6"));
}

TEST(Patterns, CupHandleNeedsEachPart) {
    const auto of = [](const std::vector<types::Bar>& bars) {
        return CupHandleOf(bars, bars.size(), 1, D("0.1")).has_value();
    };
    auto bars = CupHandle();
    // A V: only the bottom bar's low is in the bottom third (under 11.7).
    bars[2] = B("14", "13.5");
    bars[3] = B("13", "12.5");
    bars[4] = B("12", "12");
    bars[6] = B("12", "12");
    bars[7] = B("13", "12.5");
    bars[8] = B("14", "13.5");
    EXPECT_FALSE(of(bars));
    bars = CupHandle();
    bars[10] = B("14.5", "12.4");  // the handle below the half (12.55)
    EXPECT_FALSE(of(bars));
    bars[10] = B("14.5", "12.6");
    EXPECT_TRUE(of(bars));
    bars = CupHandle();
    bars[10] = B("14.9", "14.7");  // a pullback of 0.4: under the zone
    bars[11] = B("15", "14.8");
    EXPECT_FALSE(of(bars));
    bars[10] = B("14.9", "14.5");  // of 0.6
    EXPECT_TRUE(of(bars));
    bars = CupHandle();
    bars[11] = B("15.2", "14");  // already above the right rim
    EXPECT_FALSE(of(bars));
    bars = CupHandle();
    bars[9] = B("15.7", "13.5");  // rims 0.7 apart, over the zone of 0.57
    EXPECT_FALSE(of(bars));
    bars = CupHandle();
    bars[5] = B("15.05", "10");  // a high inside the cup above the rim
    EXPECT_FALSE(of(bars));
    bars = CupHandle();
    bars.push_back(B("14.6", "13.8"));
    EXPECT_TRUE(of(bars));  // a handle of 3 bars against a cup of 7
    bars.push_back(B("14.7", "13.9"));
    EXPECT_FALSE(of(bars));  // 4: over half
    // The left rim outside the window.
    EXPECT_FALSE(CupHandleOf(CupHandle(), 10, 1, D("0.1")).has_value());
    EXPECT_FALSE(CupHandleOf(CupHandle(), 13, 1, D("0.1")).has_value());
}

TEST(Patterns, CupHandleTakesTheDeepestCup) {
    // CupHandle with a cup of 8 bars and a handle of 4 whose bounce to 15.05
    // is a swing high near the rim: rims of 15.1 and 15.05 around the
    // handle's first bars also make a (shallow) cup-and-handle.
    auto bars = CupHandle();
    bars.insert(bars.begin() + 6, B("11.9", "10.05"));
    bars.resize(11);
    for (const types::Bar& bar : {B("14.5", "13.6"), B("14.4", "13.7"),
                                  B("15.05", "14"), B("14.6", "14.4")}) {
        bars.push_back(bar);
    }
    const auto shallow = CupHandleOf(std::span(bars).last(6), 6, 1, D("0.1"));
    ASSERT_TRUE(shallow.has_value());
    EXPECT_EQ(shallow->range.low, D("13.6"));
    const auto cup = CupHandleOf(bars, bars.size(), 1, D("0.1"));
    ASSERT_TRUE(cup.has_value());
    EXPECT_EQ(cup->range.high, D("15.1"));
    EXPECT_EQ(cup->range.low, D("10"));
    EXPECT_EQ(cup->handle_low, D("13.6"));
}

TEST(Patterns, CupHandleWithWiderSwings) {
    std::vector<types::Bar> bars;
    for (const types::Bar& bar : CupHandle()) {
        bars.push_back(bar);
        bars.push_back(bar);
    }
    const auto cup = CupHandleOf(bars, bars.size(), 2, D("0.1"));
    ASSERT_TRUE(cup.has_value());
    EXPECT_EQ(cup->range.high, D("15.1"));
    EXPECT_EQ(cup->range.low, D("10"));
}

TEST(Patterns, CupHandleBars) {
    EXPECT_EQ(CupHandleBars(1), 6u);
    EXPECT_EQ(CupHandleBars(2), 10u);
}

TEST(Patterns, SimpleMovingAverage) {
    const std::vector<types::Bar> bars = {B("10", "0", "1"), B("10", "0", "2"),
                                          B("10", "0", "3"), B("10", "0", "4")};
    EXPECT_EQ(Sma(bars, 2), D("3.5"));     // 3 and 4
    EXPECT_EQ(Sma(bars, 2, 1), D("2.5"));  // 2 and 3
    EXPECT_EQ(Sma(bars, 4), D("2.5"));
    EXPECT_EQ(Sma(bars, 3), D("3"));
    // Rounded to 8 places: (1 + 2 + 4) / 3 is not exact.
    const std::vector<types::Bar> thirds = {
        B("10", "0", "1"), B("10", "0", "2"), B("10", "0", "4")};
    EXPECT_EQ(Sma(thirds, 3), D("2.33333333"));
    EXPECT_FALSE(Sma(bars, 4, 1));
    EXPECT_FALSE(Sma(bars, 0));
    EXPECT_FALSE(Sma(bars, 5));
}

// Closes alone (high = low = close).
std::vector<types::Bar> Closes(std::initializer_list<const char*> closes) {
    std::vector<types::Bar> bars;
    for (const char* close : closes) {
        bars.push_back(B(close, close, close));
    }
    return bars;
}

// 60 hourly-looking bars around 1200, for values checked against an exact
// (rational) reference computation of each definition.
const std::vector<types::Bar>& Series() {
    static const std::vector<types::Bar> bars = {
        B("1236.10", "1223.78", "1227.82"), B("1234.97", "1227.08", "1234.48"),
        B("1253.59", "1233.52", "1248.11"), B("1254.07", "1242.49", "1243.08"),
        B("1265.53", "1240.89", "1260.34"), B("1261.22", "1237.43", "1241.87"),
        B("1242.58", "1236.53", "1238.99"), B("1244.63", "1218.36", "1222.70"),
        B("1228.49", "1203.86", "1205.12"), B("1226.20", "1198.67", "1223.92"),
        B("1235.57", "1223.29", "1229.61"), B("1239.23", "1225.55", "1233.24"),
        B("1235.50", "1214.80", "1215.27"), B("1219.43", "1212.31", "1218.07"),
        B("1219.54", "1209.70", "1215.23"), B("1221.07", "1196.90", "1200.05"),
        B("1209.97", "1198.20", "1202.99"), B("1208.94", "1181.37", "1187.21"),
        B("1195.29", "1183.40", "1193.37"), B("1198.97", "1170.07", "1177.36"),
        B("1183.13", "1159.32", "1159.93"), B("1167.38", "1154.85", "1165.28"),
        B("1178.58", "1160.91", "1173.14"), B("1188.18", "1168.38", "1184.97"),
        B("1193.59", "1181.27", "1188.95"), B("1191.49", "1179.38", "1181.22"),
        B("1197.83", "1178.73", "1189.85"), B("1195.73", "1170.13", "1173.20"),
        B("1179.77", "1169.69", "1174.71"), B("1189.17", "1171.77", "1184.58"),
        B("1190.26", "1183.38", "1189.52"), B("1194.76", "1187.84", "1190.48"),
        B("1204.99", "1188.93", "1201.49"), B("1224.71", "1197.18", "1219.71"),
        B("1226.55", "1200.52", "1201.31"), B("1218.33", "1195.45", "1212.62"),
        B("1228.15", "1209.14", "1224.94"), B("1236.99", "1218.86", "1233.41"),
        B("1239.68", "1228.74", "1233.75"), B("1234.70", "1213.80", "1216.56"),
        B("1223.69", "1209.17", "1215.97"), B("1216.59", "1191.15", "1198.63"),
        B("1210.53", "1192.01", "1207.36"), B("1218.00", "1202.80", "1211.03"),
        B("1218.36", "1198.73", "1202.68"), B("1225.85", "1199.13", "1219.01"),
        B("1223.73", "1196.30", "1199.93"), B("1206.18", "1185.62", "1186.81"),
        B("1187.63", "1184.58", "1187.03"), B("1201.43", "1185.71", "1198.49"),
        B("1211.26", "1194.42", "1208.73"), B("1213.81", "1203.92", "1204.74"),
        B("1209.33", "1187.44", "1191.55"), B("1196.89", "1190.15", "1194.05"),
        B("1212.00", "1188.42", "1207.60"), B("1214.83", "1194.75", "1199.00"),
        B("1205.99", "1189.80", "1193.69"), B("1215.27", "1192.15", "1212.91"),
        B("1214.71", "1194.76", "1196.30"), B("1203.04", "1183.42", "1185.80"),
    };
    return bars;
}

// Within `tolerance` (one unit in the 8th place) of `expected`.
void ExpectNear(const std::optional<types::Decimal>& actual,
                const char* expected, const char* tolerance = "0.00000001") {
    ASSERT_TRUE(actual);
    EXPECT_LE((*actual - D(expected)).Abs(), D(tolerance))
        << *actual << " against " << expected;
}

TEST(Indicators, Ema) {
    // alpha = 0.5: seeded with (1 + 2 + 3) / 3 = 2, then 3, then 4.
    const auto bars = Closes({"1", "2", "3", "4", "5"});
    EXPECT_EQ(Ema(bars, 3), D("4"));
    EXPECT_EQ(Ema(bars, 3, 1), D("3"));
    EXPECT_EQ(Ema(bars, 3, 2), D("2"));
    EXPECT_FALSE(Ema(bars, 3, 3));
    EXPECT_FALSE(Ema(bars, 0));
    EXPECT_FALSE(Ema(bars, 6));
    EXPECT_EQ(Ema(bars, 1), D("5"));  // alpha = 1: the close itself
    ExpectNear(Ema(Series(), 20), "1200.37138738");
    ExpectNear(Ema(Series(), 20, 3), "1201.39895007");
    ExpectNear(Ema(Series(), 12), "1198.71087984");
}

TEST(Indicators, Rsi) {
    // Changes +1, -1, +2; period 2: gains seeded 0.5 then 1.25, losses 0.5
    // then 0.25, so 100 * 1.25 / 1.5.
    const auto bars = Closes({"10", "11", "10", "12"});
    EXPECT_EQ(Rsi(bars, 2), D("83.33333333"));
    EXPECT_EQ(Rsi(bars, 2, 1), D("50"));  // one gain, one loss of 1
    EXPECT_EQ(Rsi(Closes({"1", "2", "3"}), 2), D("100"));
    EXPECT_EQ(Rsi(Closes({"3", "2", "1"}), 2), D("0"));
    EXPECT_EQ(Rsi(Closes({"2", "2", "2"}), 2), D("50"));
    EXPECT_FALSE(Rsi(bars, 4));  // needs period + 1 bars
    EXPECT_FALSE(Rsi(bars, 3, 1));
    EXPECT_FALSE(Rsi(bars, 0));
    ExpectNear(Rsi(Series()), "44.39322895");
    ExpectNear(Rsi(Series(), 14, 5), "51.87861662");
}

TEST(Indicators, TrueRange) {
    // A gap counts: from a close below the bar, or above it.
    EXPECT_EQ(TrueRange(B("12", "10"), D("8")), D("4"));
    EXPECT_EQ(TrueRange(B("12", "10"), D("13")), D("3"));
    EXPECT_EQ(TrueRange(B("12", "10"), D("11")), D("2"));
}

TEST(Indicators, SimpleAtr) {
    // True ranges after the first bar: 3 (12 - 9), 1 (11 - 10, or 11 - 10
    // from the close of 11), 4 (14 - 10).
    const std::vector<types::Bar> bars = {B("10", "8", "9"), B("12", "9", "11"),
                                          B("11", "10", "10.5"),
                                          B("14", "10", "13")};
    EXPECT_EQ(SimpleAtr(bars, 3), D("2.66666667"));
    EXPECT_EQ(SimpleAtr(bars, 2), D("2.5"));
    EXPECT_EQ(SimpleAtr(bars, 2, 1), D("2"));  // ending a bar earlier
    // A gap counts: from a close of 9 to a bar of 15 to 14.
    EXPECT_EQ(SimpleAtr(std::vector{B("10", "8", "9"), B("15", "14", "14")}, 1),
              D("6"));
    // Only the newest period + 1 bars count: an earlier wild bar does not.
    std::vector<types::Bar> longer = {B("100", "1", "50")};
    longer.insert(longer.end(), bars.begin(), bars.end());
    EXPECT_EQ(SimpleAtr(longer, 3), D("2.66666667"));
    EXPECT_FALSE(SimpleAtr(bars, 4));  // needs period + 1 bars
    EXPECT_FALSE(SimpleAtr(bars, 0));
    EXPECT_FALSE(SimpleAtr(bars, 3, 1));
}

TEST(Indicators, EfficiencyRatio) {
    const auto closes = [](std::initializer_list<const char*> values) {
        std::vector<types::Bar> bars;
        for (const char* v : values) {
            bars.push_back(B(v, v, v));
        }
        return bars;
    };
    EXPECT_EQ(EfficiencyRatio(closes({"10", "11", "12", "13"}), 3), D("1"));
    EXPECT_EQ(EfficiencyRatio(closes({"13", "12", "11", "10"}), 3), D("1"));
    // Net 2 over a path of 6.
    EXPECT_EQ(EfficiencyRatio(closes({"10", "12", "10", "12"}), 3),
              D("0.33333333"));
    EXPECT_EQ(EfficiencyRatio(closes({"10", "12", "10", "12"}), 2), D("0"));
    EXPECT_EQ(EfficiencyRatio(closes({"10", "10", "10"}), 2), D("0"));
    // A bar earlier: 10, 12, 10 is net 0 over 4.
    EXPECT_EQ(EfficiencyRatio(closes({"10", "12", "10", "12"}), 2, 1), D("0"));
    EXPECT_EQ(EfficiencyRatio(closes({"10", "11", "13", "12"}), 2, 1), D("1"));
    EXPECT_FALSE(EfficiencyRatio(closes({"10", "11", "12"}), 3));
    EXPECT_FALSE(EfficiencyRatio(closes({"10", "11", "12"}), 0));
}

// A 5-minute bar opening at New York `hour`:`minute` on a December 2026 day
// (EST, UTC-5).
types::Bar NyBar(int day, int hour, int minute, const char* open,
                 const char* close) {
    using namespace std::chrono;
    types::Bar bar;
    bar.open_time = types::Timestamp(sys_days{year{2026} / December / day} +
                                     hours(hour + 5) + minutes(minute));
    bar.open = D(open);
    bar.close = D(close);
    bar.high = std::max(bar.open, bar.close);
    bar.low = std::min(bar.open, bar.close);
    return bar;
}

types::MarketHours UsRegular() {
    return types::MarketHours(std::make_shared<types::UsEquityCalendar>(),
                              false);
}

TEST(Indicators, NoiseArea) {
    // Monday to Wednesday, Dec 14-16 2026: 09:30, 09:35 and 09:40 bars.
    const std::vector<types::Bar> bars = {
        NyBar(14, 9, 30, "100", "100.5"), NyBar(14, 9, 35, "100.5", "102"),
        NyBar(14, 9, 40, "102", "101"),  // 09:40: +1% from 100
        NyBar(15, 9, 30, "200", "199"),   NyBar(15, 9, 35, "199", "202"),
        NyBar(15, 9, 40, "202", "194"),  // -3% from 200; the last close
        NyBar(16, 9, 30, "150", "151"),   NyBar(16, 9, 35, "151", "152"),
        NyBar(16, 9, 40, "152", "153"),
    };
    const auto hours = UsRegular();
    auto area = NoiseAreaOf(bars, hours, 2);
    ASSERT_TRUE(area);
    EXPECT_EQ(area->sigma, D("0.02"));  // (1% + 3%) / 2
    EXPECT_EQ(area->open, D("150"));
    EXPECT_EQ(area->previous_close, D("194"));
    EXPECT_EQ(area->upper, D("197.88"));  // max(150, 194) * 1.02
    EXPECT_EQ(area->lower, D("147"));     // min(150, 194) * 0.98
    // At 09:35 (a bar earlier): +2% and +1%.
    area = NoiseAreaOf(bars, hours, 2, 1);
    ASSERT_TRUE(area);
    EXPECT_EQ(area->sigma, D("0.015"));
    EXPECT_EQ(area->upper, D("196.91"));
    // One day: only the session before.
    area = NoiseAreaOf(bars, hours, 1);
    ASSERT_TRUE(area);
    EXPECT_EQ(area->sigma, D("0.03"));
    // At today's open the move is from the opening bar's open to its close.
    area = NoiseAreaOf(bars, hours, 2, 2);
    ASSERT_TRUE(area);
    EXPECT_EQ(area->sigma, D("0.005"));  // (0.5% + 0.5%) / 2
    // Not enough sessions, or none asked for.
    EXPECT_FALSE(NoiseAreaOf(bars, hours, 3));
    EXPECT_FALSE(NoiseAreaOf(bars, hours, 0));
    // A market that never closes has no sessions.
    EXPECT_FALSE(NoiseAreaOf(bars, *types::MarketHours::AlwaysOpen(), 2));
}

TEST(Indicators, NoiseAreaPassesOverSessionsWithoutTheBar) {
    // Friday Dec 11 has every bar; Monday Dec 14 stops at 09:35 (a gap at
    // 09:40); the weekend between is no session at all.
    const std::vector<types::Bar> bars = {
        NyBar(11, 9, 30, "100", "100"), NyBar(11, 9, 35, "100", "101"),
        NyBar(11, 9, 40, "101", "104"),  // +4%
        NyBar(14, 9, 30, "50", "50"),   NyBar(14, 9, 35, "50", "51"),
        NyBar(15, 9, 30, "80", "80"),   NyBar(15, 9, 35, "80", "81"),
        NyBar(15, 9, 40, "81", "82"),
    };
    const auto area = NoiseAreaOf(bars, UsRegular(), 1);
    ASSERT_TRUE(area);
    EXPECT_EQ(area->sigma, D("0.04"));         // Friday's, Monday passed over
    EXPECT_EQ(area->previous_close, D("51"));  // Monday's last close
    EXPECT_EQ(area->upper, D("83.2"));         // 80 * 1.04
    EXPECT_EQ(area->lower, D("48.96"));        // 51 * 0.96
}

TEST(Indicators, NoiseAreaNeedsTodaysOpenAndASession) {
    const auto hours = UsRegular();
    // Today's opening bar is missing.
    std::vector<types::Bar> bars = {NyBar(14, 9, 30, "100", "100"),
                                    NyBar(14, 9, 35, "100", "101"),
                                    NyBar(15, 9, 35, "80", "81")};
    EXPECT_FALSE(NoiseAreaOf(bars, hours, 1));
    // The newest bar is before the open.
    bars = {NyBar(14, 9, 30, "100", "100"), NyBar(15, 8, 0, "80", "81")};
    EXPECT_FALSE(NoiseAreaOf(bars, hours, 1));
    // A bar outside the session between them is not the previous close.
    bars = {NyBar(14, 9, 30, "100", "100"), NyBar(14, 9, 35, "100", "101"),
            NyBar(14, 17, 0, "101", "120"),  // after hours
            NyBar(15, 9, 30, "80", "80"), NyBar(15, 9, 35, "80", "81")};
    const auto area = NoiseAreaOf(bars, hours, 1);
    ASSERT_TRUE(area);
    EXPECT_EQ(area->previous_close, D("101"));
    EXPECT_EQ(area->sigma, D("0.01"));
}

TEST(Indicators, Atr) {
    // True ranges 2, 4 and 1; period 2: seeded 3, then 3 + (1 - 3) / 2.
    const std::vector<types::Bar> bars = {
        B("10", "10", "10"), B("11", "9", "10"), B("14", "12", "13"),
        B("13", "12", "12")};
    EXPECT_EQ(Atr(bars, 2), D("2"));
    EXPECT_EQ(Atr(bars, 2, 1), D("3"));
    EXPECT_FALSE(Atr(bars, 2, 2));
    EXPECT_FALSE(Atr(bars, 4));
    EXPECT_FALSE(Atr(bars, 0));
    ExpectNear(Atr(Series()), "18.13856820");
    ExpectNear(Atr(Series(), 14, 2), "17.87650514");
}

TEST(Indicators, Volatility) {
    // Returns +10% and -10%: mean 0, sample variance 0.02.
    const auto bars = Closes({"100", "110", "99"});
    EXPECT_EQ(Volatility(bars, 2), D("0.14142136"));
    EXPECT_EQ(Volatility(bars, 2, 4), D("0.28284271"));  // 2 x per bar
    // The last two returns only, of a longer series; and `back`.
    const auto longer = Closes({"50", "100", "110", "99"});
    EXPECT_EQ(Volatility(longer, 2), D("0.14142136"));
    EXPECT_EQ(Volatility(longer, 2, 1, 1), D("0.63639610"));  // +100%, +10%
    const auto flat = Closes({"5", "5", "5"});
    EXPECT_EQ(Volatility(flat, 2), D("0"));
    EXPECT_FALSE(Volatility(bars, 3));     // needs period + 1 bars
    EXPECT_FALSE(Volatility(bars, 1));     // a deviation needs two returns
    EXPECT_FALSE(Volatility(bars, 2, 0));  // no periods a year
    EXPECT_FALSE(Volatility(Closes({"1", "0", "1"}), 2));
    // Half a basis point a bar, annualized over a year of 1-minute bars,
    // keeps its digits: returns +0.000050000 and -0.000049998.
    EXPECT_EQ(Volatility(Closes({"100", "100.005", "100"}), 2, 525600),
              D("0.05126300"));
    // A 1,000-fold jump neither overflows nor fails.
    EXPECT_TRUE(Volatility(Closes({"1", "1000", "1"}), 2, 525600));
}

TEST(Indicators, Bollinger) {
    // Mean 5, population deviation exactly 2.
    const auto bars = Closes({"2", "4", "4", "4", "5", "5", "7", "9"});
    const auto bands = Bollinger(bars, 8);
    ASSERT_TRUE(bands);
    EXPECT_EQ(bands->middle, D("5"));
    EXPECT_EQ(bands->deviation, D("2"));
    EXPECT_EQ(bands->upper, D("9"));
    EXPECT_EQ(bands->lower, D("1"));
    // 5, 5, 7, 9: mean 6.5, variance 2.75.
    const auto last4 = Bollinger(bars, 4, D("1"));
    ASSERT_TRUE(last4);
    EXPECT_EQ(last4->deviation, D("1.65831240"));
    EXPECT_EQ(last4->upper, D("8.15831240"));
    const auto flat = Bollinger(bars, 3, D("0"), 4);  // 4, 4, 4
    ASSERT_TRUE(flat);
    EXPECT_EQ(flat->deviation, D("0"));
    EXPECT_EQ(flat->upper, flat->lower);
    EXPECT_FALSE(Bollinger(bars, 8, D("-1")));
    EXPECT_FALSE(Bollinger(bars, 8, D("2"), 1));
    EXPECT_FALSE(Bollinger(bars, 0));

    const auto series = Bollinger(Series());
    ASSERT_TRUE(series);
    EXPECT_EQ(series->middle, D("1201.0655"));
    ExpectNear(series->upper, "1220.08731219");
    ExpectNear(series->lower, "1182.04368781");
    ExpectNear(series->deviation, "9.51090610");
    const auto wide = Bollinger(Series(), 20, D("2.5"), 1);
    ASSERT_TRUE(wide);
    ExpectNear(wide->upper, "1226.11467989");
    ExpectNear(wide->lower, "1179.09232011");
}

TEST(Indicators, BollingerLargePrices) {
    // Six-figure prices (BTC) swinging by thousands: the squares stay exact.
    const auto bars =
        Closes({"100000", "104000", "96000", "108000", "92000", "100000"});
    const auto bands = Bollinger(bars, 6, D("2"));
    ASSERT_TRUE(bands);
    EXPECT_EQ(bands->middle, D("100000"));
    // Squares 0, 16e6, 16e6, 64e6, 64e6, 0: variance 160e6 / 6.
    EXPECT_EQ(bands->deviation, D("5163.97779494"));
}

TEST(Indicators, Keltner) {
    // Closes 9, 11, 13, 15 (EMA(3): seed 11, then 13); TRs 3, 5, 2 (ATR(2):
    // seed 4, then 3).
    const std::vector<types::Bar> bars = {
        B("10", "8", "9"), B("12", "10", "11"), B("16", "11", "13"),
        B("15", "13", "15")};
    const auto newest = Keltner(bars, 3, 2, D("2"));
    ASSERT_TRUE(newest);
    EXPECT_EQ(newest->middle, D("13"));
    EXPECT_EQ(newest->atr, D("3"));
    EXPECT_EQ(newest->upper, D("19"));
    EXPECT_EQ(newest->lower, D("7"));
    const auto prev = Keltner(bars, 3, 2, D("2"), 1);
    ASSERT_TRUE(prev);
    EXPECT_EQ(prev->middle, D("11"));
    EXPECT_EQ(prev->atr, D("4"));
    EXPECT_EQ(prev->upper, D("19"));
    EXPECT_EQ(prev->lower, D("3"));

    // Unrounded ATR in the offset: TRs 2, 2, 3 give ATR(3) = 7/3, so 3 * ATR
    // is 7 rather than 3 * 2.33333333.
    const std::vector<types::Bar> thirds = {
        B("10", "10", "10"), B("12", "10", "10"), B("12", "10", "10"),
        B("13", "10", "10")};
    const auto exact_offset = Keltner(thirds, 2, 3, D("3"));
    ASSERT_TRUE(exact_offset);
    EXPECT_EQ(exact_offset->middle, D("10"));
    EXPECT_EQ(exact_offset->atr, D("2.33333333"));
    EXPECT_EQ(exact_offset->upper, D("17"));
    EXPECT_EQ(exact_offset->lower, D("3"));

    // Zero multiplier and flat zero-range bars collapse the channels.
    const auto zero_mult = Keltner(bars, 3, 2, D("0"));
    ASSERT_TRUE(zero_mult);
    EXPECT_EQ(zero_mult->upper, zero_mult->middle);
    EXPECT_EQ(zero_mult->lower, zero_mult->middle);
    const auto flat = Keltner(Closes({"5", "5", "5"}), 2, 2, D("2"));
    ASSERT_TRUE(flat);
    EXPECT_EQ(flat->atr, D("0"));
    EXPECT_EQ(flat->upper, D("5"));
    EXPECT_EQ(flat->lower, D("5"));

    // Warmup needs max(ema_period, atr_period + 1) bars; invalid inputs fail.
    EXPECT_FALSE(Keltner(bars, 5, 2, D("2")));     // EMA needs 5 bars
    EXPECT_FALSE(Keltner(bars, 2, 4, D("2")));     // ATR needs 5 bars
    EXPECT_TRUE(Keltner(bars, 4, 3, D("2")));      // both fit in 4 bars
    EXPECT_FALSE(Keltner(bars, 3, 2, D("2"), 2));  // 2 bars left
    EXPECT_FALSE(Keltner(bars, 0, 2, D("2")));
    EXPECT_FALSE(Keltner(bars, 3, 0, D("2")));
    EXPECT_FALSE(Keltner(bars, 3, 2, D("-0.5")));

    const auto series = Keltner(Series());
    ASSERT_TRUE(series);
    ExpectNear(series->middle, "1200.37138738");
    ExpectNear(series->upper, "1236.92423272");
    ExpectNear(series->lower, "1163.81854204");
    ExpectNear(series->atr, "18.27642267");
    const auto squeeze = Keltner(Series(), 20, 20, D("1.5"), 3);
    ASSERT_TRUE(squeeze);
    ExpectNear(squeeze->middle, "1201.39895007");
    ExpectNear(squeeze->upper, "1227.72323483");
    ExpectNear(squeeze->lower, "1175.07466531");
    ExpectNear(squeeze->atr, "17.54952318");
}

TEST(Indicators, Adx) {
    // Period 2 (alpha = 1/2), 5 bars (4 transitions):
    //   bar 1: +DM = 3, -DM = 0, TR = 4
    //   bar 2: +DM = 0, -DM = 3, TR = 6 -> +DM_s = 1.5, -DM_s = 1.5, ATR = 5,
    //          DX = 0
    //   bar 3: +DM = 4, -DM = 0, TR = 9 -> +DM_s = 2.75, -DM_s = 0.75,
    //          ATR = 7, +DI = 275/7, -DI = 75/7, DX = 400/7, ADX = 200/7
    //   bar 4: outside bar with up = down = 2 (tie -> +DM = -DM = 0), TR = 13
    //          -> +DM_s = 1.375, -DM_s = 0.375, ATR = 10, +DI = 13.75,
    //          -DI = 3.75, DX = 400/7, ADX = 300/7
    const std::vector<types::Bar> bars = {B("10", "8", "9"), B("13", "9", "12"),
                                          B("12", "6", "7"), B("16", "7", "15"),
                                          B("18", "5", "11")};
    const auto first = Adx(bars, 2, 1);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->adx, D("28.57142857"));
    EXPECT_EQ(first->plus_di, D("39.28571429"));
    EXPECT_EQ(first->minus_di, D("10.71428571"));
    const auto second = Adx(bars, 2);
    ASSERT_TRUE(second);
    EXPECT_EQ(second->adx, D("42.85714286"));
    EXPECT_EQ(second->plus_di, D("13.75"));
    EXPECT_EQ(second->minus_di, D("3.75"));
    EXPECT_FALSE(Adx(bars, 2, 2));  // 3 bars < 2 * period

    // Pure one-way moves reach ADX = 100; flat and inside-bar series stay 0
    // without dividing by zero.
    const auto up = Adx(Closes({"1", "2", "3", "4"}), 2);
    ASSERT_TRUE(up);
    EXPECT_EQ(up->adx, D("100"));
    EXPECT_EQ(up->plus_di, D("100"));
    EXPECT_EQ(up->minus_di, D("0"));
    const auto down = Adx(Closes({"4", "3", "2", "1"}), 2);
    ASSERT_TRUE(down);
    EXPECT_EQ(down->adx, D("100"));
    EXPECT_EQ(down->plus_di, D("0"));
    EXPECT_EQ(down->minus_di, D("100"));

    const auto flat = Adx(Closes({"10", "10", "10", "10"}), 2);
    ASSERT_TRUE(flat);
    EXPECT_EQ(flat->adx, D("0"));
    EXPECT_EQ(flat->plus_di, D("0"));
    EXPECT_EQ(flat->minus_di, D("0"));
    const std::vector<types::Bar> inside = {
        B("14", "10", "12"), B("13", "11", "12"), B("12.5", "11.5", "12"),
        B("12.2", "11.8", "12")};
    const auto quiet = Adx(inside, 2);
    ASSERT_TRUE(quiet);
    EXPECT_EQ(quiet->adx, D("0"));
    EXPECT_EQ(quiet->plus_di, D("0"));
    EXPECT_EQ(quiet->minus_di, D("0"));

    // A 9-digit initial TR (100,000,000) with an 8-digit +DM/-DM (99,999,999),
    // followed by smaller +DM == TR / -DM == TR steps, keeps +DI and -DI
    // within [0, 100] despite different peak digit counts.
    {
        const auto bar = [](const types::Decimal& high,
                            const types::Decimal& low,
                            const types::Decimal& close) {
            types::Bar out;
            out.high = high;
            out.low = low;
            out.open = out.close = close;
            return out;
        };
        std::vector<types::Bar> spike_up = {B("2", "1", "1"),
                                            B("100000001", "1", "100000001")};
        types::Decimal level = D("100000001");
        for (int i = 0; i < 36; ++i) {
            const types::Decimal next = level + D("10");
            spike_up.push_back(bar(next, level, next));
            spike_up.push_back(bar(next, next, next));
            level = next;
        }
        const auto bounded_up = Adx(spike_up, 3);
        ASSERT_TRUE(bounded_up);
        EXPECT_LE(bounded_up->plus_di, D("100"));
        EXPECT_LE(bounded_up->minus_di, D("100"));
        EXPECT_LE(bounded_up->adx, D("100"));

        std::vector<types::Bar> spike_down = {
            B("200000001", "200000000", "200000001"),
            B("200000001", "100000001", "100000001")};
        level = D("100000001");
        for (int i = 0; i < 36; ++i) {
            const types::Decimal next = level - D("10");
            spike_down.push_back(bar(level, next, next));
            spike_down.push_back(bar(next, next, next));
            level = next;
        }
        const auto bounded_down = Adx(spike_down, 3);
        ASSERT_TRUE(bounded_down);
        EXPECT_LE(bounded_down->plus_di, D("100"));
        EXPECT_LE(bounded_down->minus_di, D("100"));
        EXPECT_LE(bounded_down->adx, D("100"));
    }

    EXPECT_FALSE(Adx(Closes({"1", "2", "3"}), 2));  // needs 2 * period bars
    EXPECT_FALSE(Adx(bars, 0));

    const auto series = Adx(Series());
    ASSERT_TRUE(series);
    ExpectNear(series->adx, "12.80210150");
    ExpectNear(series->plus_di, "20.76760126");
    ExpectNear(series->minus_di, "19.04807262");
    const auto earlier = Adx(Series(), 14, 5);
    ASSERT_TRUE(earlier);
    ExpectNear(earlier->adx, "12.92102677");
    ExpectNear(earlier->plus_di, "25.38071891");
    ExpectNear(earlier->minus_di, "19.68668751");
}

TEST(Indicators, Supertrend) {
    // Period 2, multiplier 2 across 10 bars: exercises bearish seed, upper
    // clamp, downward ratchet, lower reset + bullish breakout flip, upper
    // reset + upward ratchet, lower clamp, bearish breakdown flip, and lower
    // reset after breakdown.
    const std::vector<types::Bar> bars = {
        B("20", "18", "19"), B("21", "19", "20"), B("21", "19", "20"),
        B("22", "16", "18"), B("17", "15", "15"), B("25", "21", "24"),
        B("27", "25", "26"), B("27", "19", "20"), B("19", "15", "16"),
        B("17", "13", "14")};
    const auto at = [&](std::size_t back) {
        return Supertrend(bars, 2, D("2"), back);
    };
    // Seed at bar 2: ATR = 2, mid = 20 -> [16, 24], bearish.
    ASSERT_TRUE(at(7));
    EXPECT_FALSE(at(7)->bullish);
    EXPECT_EQ(at(7)->value, D("24"));
    EXPECT_EQ(at(7)->upper, D("24"));
    EXPECT_EQ(at(7)->lower, D("16"));
    // Bar 3: basic [11, 27] clamped to [16, 24] while prev_close = 20.
    EXPECT_FALSE(at(6)->bullish);
    EXPECT_EQ(at(6)->upper, D("24"));
    EXPECT_EQ(at(6)->lower, D("16"));
    // Bar 4: basic_upper = 23 ratchets upper down; close = 15 (< lower = 16).
    EXPECT_FALSE(at(5)->bullish);
    EXPECT_EQ(at(5)->value, D("23"));
    EXPECT_EQ(at(5)->lower, D("16"));
    // Bar 5: prev_close = 15 < 16 resets lower to 9.5; close = 24 > 23 flips
    // bullish.
    EXPECT_TRUE(at(4)->bullish);
    EXPECT_EQ(at(4)->value, D("9.5"));
    EXPECT_EQ(at(4)->upper, D("23"));
    // Bar 6: prev_close = 24 > 23 resets upper to 35.75; lower ratchets up to
    // 16.25.
    EXPECT_TRUE(at(3)->bullish);
    EXPECT_EQ(at(3)->value, D("16.25"));
    EXPECT_EQ(at(3)->upper, D("35.75"));
    // Bar 7: basic_lower = 10.125 clamped at 16.25; close = 20 stays bullish.
    EXPECT_TRUE(at(2)->bullish);
    EXPECT_EQ(at(2)->value, D("16.25"));
    EXPECT_EQ(at(2)->upper, D("35.75"));
    // Bar 8: close = 16 < 16.25 flips bearish; upper ratchets down to 28.4375.
    EXPECT_FALSE(at(1)->bullish);
    EXPECT_EQ(at(1)->value, D("28.4375"));
    EXPECT_EQ(at(1)->lower, D("16.25"));
    // Bar 9: prev_close = 16 < 16.25 resets lower to 5.28125; upper ratchets
    // to 24.71875.
    EXPECT_FALSE(at(0)->bullish);
    EXPECT_EQ(at(0)->value, D("24.71875"));
    EXPECT_EQ(at(0)->lower, D("5.28125"));
    EXPECT_FALSE(at(8));  // 2 bars < period + 1

    // Zero multiplier: bands equal (high + low) / 2, bullish iff close > mid.
    const auto seed_up = Supertrend(
        std::vector{B("10", "10", "10"), B("12", "10", "12")}, 1, D("0"));
    ASSERT_TRUE(seed_up);
    EXPECT_TRUE(seed_up->bullish);
    EXPECT_EQ(seed_up->value, D("11"));
    const auto flat = Supertrend(Closes({"7", "7", "7"}), 2, D("3"));
    ASSERT_TRUE(flat);
    EXPECT_FALSE(flat->bullish);
    EXPECT_EQ(flat->value, D("7"));

    EXPECT_FALSE(Supertrend(bars, 0, D("3")));
    EXPECT_FALSE(Supertrend(bars, 2, D("-1")));

    const auto series = Supertrend(Series());
    ASSERT_TRUE(series);
    EXPECT_TRUE(series->bullish);
    ExpectNear(series->value, "1181.75968434");
    ExpectNear(series->upper, "1240.83234532");
    ExpectNear(series->lower, "1181.75968434");
    const auto bearish_leg = Supertrend(Series(), 10, D("3"), 30);
    ASSERT_TRUE(bearish_leg);
    EXPECT_FALSE(bearish_leg->bullish);
    ExpectNear(bearish_leg->value, "1215.85018237");
    ExpectNear(bearish_leg->lower, "1136.15771606");
}

TEST(Indicators, Macd) {
    // fast 2 (alpha 2/3), slow 3 (alpha 1/2), signal 2 on closes 1..5:
    // fast EMA 1.5, 2.5, 3.5, 4.5; slow 2, 3, 4; line 0.5 three times, so
    // the signal is 0.5 and the histogram 0.
    const auto bars = Closes({"1", "2", "3", "4", "5"});
    const auto macd = Macd(bars, 2, 3, 2);
    ASSERT_TRUE(macd);
    EXPECT_EQ(macd->line, D("0.5"));
    EXPECT_EQ(macd->signal, D("0.5"));
    EXPECT_EQ(macd->histogram, D("0"));
    EXPECT_TRUE(Macd(bars, 2, 3, 2, 1));   // 4 bars = slow + signal - 1
    EXPECT_FALSE(Macd(bars, 2, 3, 2, 2));  // 3 bars
    EXPECT_FALSE(Macd(bars, 3, 3, 2));     // fast must be below slow
    EXPECT_FALSE(Macd(bars, 0, 3, 2));
    EXPECT_FALSE(Macd(bars, 2, 3, 0));

    const auto series = Macd(Series());
    ASSERT_TRUE(series);
    ExpectNear(series->line, "-2.94218074");
    ExpectNear(series->signal, "-2.28133297");
    ExpectNear(series->histogram, "-0.66084776");
    const auto earlier = Macd(Series(), 12, 26, 9, 4);
    ASSERT_TRUE(earlier);
    ExpectNear(earlier->line, "-2.35492492");
    ExpectNear(earlier->signal, "-2.23586229");
    ExpectNear(earlier->histogram, "-0.11906263");
}

types::Bar Vb(int sec, const char* high, const char* low, const char* close,
              const char* volume) {
    types::Bar bar = B(high, low, close);
    bar.open_time = types::FromEpochSeconds(sec);
    bar.volume = D(volume);
    return bar;
}

TEST(Indicators, SessionVwap) {
    // Typical prices 100 (vol 10), 104 (vol 30), 110 (vol 10):
    //   volume = 50, middle = 5220 / 50 = 104.4
    //   variance = (10 * 4.4^2 + 30 * 0.4^2 + 10 * 5.6^2) / 50 = 10.24
    //   deviation = 3.2, width = 2 -> [98, 110.8].
    const auto open = types::FromEpochSeconds(600);
    const auto close_time = types::FromEpochSeconds(780);
    const std::vector<types::Bar> session = {
        Vb(600, "102", "98", "100", "10"),
        Vb(660, "108", "100", "104", "30"),
        Vb(720, "113", "107", "110", "10"),
    };
    const auto full = SessionVwap(session, open);
    ASSERT_TRUE(full);
    EXPECT_EQ(full->middle, D("104.4"));
    EXPECT_EQ(full->deviation, D("3.2"));
    EXPECT_EQ(full->upper, D("110.8"));
    EXPECT_EQ(full->lower, D("98"));
    EXPECT_EQ(full->volume, D("50"));

    // First bar alone (back = 2): deviation is 0 and bands collapse to middle.
    const auto first = SessionVwap(session, open, D("2"), 2);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->middle, D("100"));
    EXPECT_EQ(first->deviation, D("0"));
    EXPECT_EQ(first->upper, D("100"));
    EXPECT_EQ(first->lower, D("100"));
    EXPECT_EQ(first->volume, D("10"));

    // First two bars (back = 1): middle = 103, variance = 3, dev = sqrt(3).
    const auto second = SessionVwap(session, open, D("2"), 1);
    ASSERT_TRUE(second);
    EXPECT_EQ(second->middle, D("103"));
    EXPECT_EQ(second->deviation, D("1.73205081"));
    EXPECT_EQ(second->upper, D("106.46410162"));
    EXPECT_EQ(second->lower, D("99.53589838"));
    EXPECT_EQ(second->volume, D("40"));

    // Zero width collapses upper and lower onto middle while keeping deviation.
    const auto zero_w = SessionVwap(session, open, D("0"));
    ASSERT_TRUE(zero_w);
    EXPECT_EQ(zero_w->middle, D("104.4"));
    EXPECT_EQ(zero_w->upper, D("104.4"));
    EXPECT_EQ(zero_w->lower, D("104.4"));
    EXPECT_EQ(zero_w->deviation, D("3.2"));

    // Multi-session reset and after-hours exclusion: bars with open_time <
    // start or open_time >= *end (even carrying wild prices or negative
    // volumes outside the session window) are ignored.
    std::vector<types::Bar> multi = {
        Vb(480, "9999", "9999", "9999", "5000"),
        Vb(540, "5000", "5000", "5000", "-1"),
    };
    multi.insert(multi.end(), session.begin(), session.end());
    multi.push_back(Vb(780, "200", "194", "197", "25"));
    multi.push_back(Vb(840, "206", "200", "203", "75"));

    const auto rth = SessionVwap(multi, open, D("2"), 0, close_time);
    ASSERT_TRUE(rth);
    EXPECT_EQ(rth->middle, D("104.4"));
    EXPECT_EQ(rth->deviation, D("3.2"));
    EXPECT_EQ(rth->upper, D("110.8"));
    EXPECT_EQ(rth->lower, D("98"));
    EXPECT_EQ(rth->volume, D("50"));

    // Advancing `start` to the next session resets the anchor cleanly.
    const auto next_first = SessionVwap(multi, close_time, D("2"), 1);
    ASSERT_TRUE(next_first);
    EXPECT_EQ(next_first->middle, D("197"));
    EXPECT_EQ(next_first->deviation, D("0"));
    EXPECT_EQ(next_first->volume, D("25"));
    const auto next_both = SessionVwap(multi, close_time);
    ASSERT_TRUE(next_both);
    EXPECT_EQ(next_both->middle, D("201.5"));
    EXPECT_EQ(next_both->deviation, D("2.59807621"));
    EXPECT_EQ(next_both->volume, D("100"));

    // Exact 3 * typical_price avoids per-bar / 3 rounding loss, and the offset
    // multiplies the unrounded deviation:
    //   1) Identical repeating-third typical prices (31/3) have deviation 0.
    const std::vector<types::Bar> same_third = {
        Vb(600, "11", "10", "10", "3"),
        Vb(660, "12", "10", "9", "7"),
    };
    const auto flat_third = SessionVwap(same_third, open);
    ASSERT_TRUE(flat_third);
    EXPECT_EQ(flat_third->middle, D("10.33333333"));
    EXPECT_EQ(flat_third->deviation, D("0"));
    EXPECT_EQ(flat_third->upper, flat_third->middle);
    EXPECT_EQ(flat_third->lower, flat_third->middle);

    //   2) Weighted repeating thirds: (1 * 31/3 + 2 * 34/3) / 3 = 11 exactly,
    //      deviation = sqrt(2) / 3.
    const std::vector<types::Bar> weighted_thirds = {
        Vb(600, "11", "10", "10", "1"),
        Vb(660, "12", "11", "11", "2"),
    };
    const auto exact_mid = SessionVwap(weighted_thirds, open, D("1"));
    ASSERT_TRUE(exact_mid);
    EXPECT_EQ(exact_mid->middle, D("11"));
    EXPECT_EQ(exact_mid->deviation, D("0.47140452"));

    //   3) Unrounded deviation = 2/3 with width = 3 gives offset = 2, not
    //      3 * 0.66666667 = 2.00000001.
    const std::vector<types::Bar> exact_off_bars = {
        Vb(600, "11", "10", "10", "1"),
        Vb(660, "13", "11", "11", "1"),
    };
    const auto exact_off = SessionVwap(exact_off_bars, open, D("3"));
    ASSERT_TRUE(exact_off);
    EXPECT_EQ(exact_off->middle, D("11"));
    EXPECT_EQ(exact_off->deviation, D("0.66666667"));
    EXPECT_EQ(exact_off->upper, D("13"));
    EXPECT_EQ(exact_off->lower, D("9"));

    // Quiet zero-volume bars inside the session add 0 weight without failing,
    // whereas an all-zero-volume session answers nullopt.
    const std::vector<types::Bar> with_quiet = {
        Vb(600, "5000", "5000", "5000", "0"),
        session[0],
        Vb(630, "1", "1", "1", "0"),
        session[1],
        session[2],
        Vb(750, "9999", "9999", "9999", "0"),
    };
    const auto quiet_ok = SessionVwap(with_quiet, open);
    ASSERT_TRUE(quiet_ok);
    EXPECT_EQ(quiet_ok->middle, D("104.4"));
    EXPECT_EQ(quiet_ok->deviation, D("3.2"));
    EXPECT_EQ(quiet_ok->upper, D("110.8"));
    EXPECT_EQ(quiet_ok->lower, D("98"));
    EXPECT_EQ(quiet_ok->volume, D("50"));

    const std::vector<types::Bar> all_zero = {
        Vb(600, "100", "99", "100", "0"),
        Vb(660, "102", "100", "101", "0"),
    };
    EXPECT_FALSE(SessionVwap(all_zero, open));

    // Invalid inputs and empty session windows answer nullopt.
    EXPECT_FALSE(SessionVwap({}, open));
    EXPECT_FALSE(SessionVwap(session, open, D("2"), 3));
    EXPECT_FALSE(SessionVwap(session, open, D("2"), 4));
    EXPECT_FALSE(SessionVwap(session, open, D("-0.01")));
    EXPECT_FALSE(SessionVwap(session, open, D("2"), 0, open));
    EXPECT_FALSE(
        SessionVwap(session, open, D("2"), 0, types::FromEpochSeconds(599)));
    EXPECT_FALSE(SessionVwap(session, types::FromEpochSeconds(900)));
    EXPECT_FALSE(
        SessionVwap(session, types::FromEpochSeconds(500), D("2"), 0, open));
    const std::vector<types::Bar> neg_vol = {
        Vb(600, "102", "98", "100", "50"),
        Vb(660, "104", "100", "102", "-0.00000001"),
    };
    EXPECT_FALSE(SessionVwap(neg_vol, open));

    // Negative and zero-crossing prices (e.g. mirrored bars or spread series).
    const std::vector<types::Bar> mirrored = {
        Vb(600, "-98", "-102", "-100", "10"),
        Vb(660, "-100", "-108", "-104", "30"),
        Vb(720, "-107", "-113", "-110", "10"),
    };
    const auto neg_vwap = SessionVwap(mirrored, open);
    ASSERT_TRUE(neg_vwap);
    EXPECT_EQ(neg_vwap->middle, D("-104.4"));
    EXPECT_EQ(neg_vwap->deviation, D("3.2"));
    EXPECT_EQ(neg_vwap->upper, D("-98"));
    EXPECT_EQ(neg_vwap->lower, D("-110.8"));
    EXPECT_EQ(neg_vwap->volume, D("50"));

    const std::vector<types::Bar> crossing = {
        Vb(600, "-48", "-54", "-50", "5"),
        Vb(660, "25", "19", "21", "2"),
        Vb(720, "-8", "-14", "-10", "3"),
    };
    const auto cross_vwap = SessionVwap(crossing, open);
    ASSERT_TRUE(cross_vwap);
    EXPECT_EQ(cross_vwap->middle, D("-24.2"));
    EXPECT_EQ(cross_vwap->deviation, D("28.73913321"));
    EXPECT_EQ(cross_vwap->upper, D("33.27826642"));
    EXPECT_EQ(cross_vwap->lower, D("-81.67826642"));
    EXPECT_EQ(cross_vwap->volume, D("10"));

    const std::vector<types::Bar> sub_unit_neg = {
        Vb(600, "-0.2", "-0.8", "-0.5", "2"),
        Vb(660, "0.8", "0.2", "0.5", "1"),
    };
    const auto sub_neg = SessionVwap(sub_unit_neg, open);
    ASSERT_TRUE(sub_neg);
    EXPECT_EQ(sub_neg->middle, D("-0.16666667"));
    const std::vector<types::Bar> tiny_neg = {
        Vb(600, "-0.000000001", "-0.000000001", "-0.000000001", "1"),
    };
    const auto zero_mid = SessionVwap(tiny_neg, open);
    ASSERT_TRUE(zero_mid);
    EXPECT_EQ(zero_mid->middle, D("0"));

    // Exact rational reference check on the 60-bar Series().
    std::vector<types::Bar> series = Series();
    for (std::size_t i = 0; i < series.size(); ++i) {
        series[i].open_time =
            types::FromEpochSeconds(static_cast<std::int64_t>(i) * 60);
        const auto whole = static_cast<std::int64_t>(100 + (i * 37) % 250);
        const auto cents = static_cast<std::int64_t>((i % 4) * 25);
        series[i].volume = types::Decimal(whole * 100 + cents, 2);
    }
    const auto s_all = SessionVwap(series, types::FromEpochSeconds(0));
    ASSERT_TRUE(s_all);
    ExpectNear(s_all->middle, "1206.04907808");
    ExpectNear(s_all->upper, "1247.50810166");
    ExpectNear(s_all->lower, "1164.59005450");
    ExpectNear(s_all->deviation, "20.72951179");
    EXPECT_EQ(s_all->volume, D("13512.5"));

    const auto s_half = SessionVwap(series, types::FromEpochSeconds(1800));
    ASSERT_TRUE(s_half);
    ExpectNear(s_half->middle, "1205.39746046");
    ExpectNear(s_half->upper, "1228.88784629");
    ExpectNear(s_half->lower, "1181.90707463");
    ExpectNear(s_half->deviation, "11.74519292");
    EXPECT_EQ(s_half->volume, D("6906.75"));

    const auto s_back =
        SessionVwap(series, types::FromEpochSeconds(1800), D("1.5"), 5);
    ASSERT_TRUE(s_back);
    ExpectNear(s_back->middle, "1206.52366826");
    ExpectNear(s_back->upper, "1224.76575695");
    ExpectNear(s_back->lower, "1188.28157957");
    ExpectNear(s_back->deviation, "12.16139246");
    EXPECT_EQ(s_back->volume, D("5859.5"));

    const auto s_slice = SessionVwap(series, types::FromEpochSeconds(600),
                                     D("2"), 0, types::FromEpochSeconds(2400));
    ASSERT_TRUE(s_slice);
    ExpectNear(s_slice->middle, "1199.79055162");
    ExpectNear(s_slice->upper, "1240.59865710");
    ExpectNear(s_slice->lower, "1158.98244614");
    ExpectNear(s_slice->deviation, "20.40405274");
    EXPECT_EQ(s_slice->volume, D("6956.75"));
}

TEST(Indicators, SessionVwapPrecisionAndOverflow) {
    const auto open = types::FromEpochSeconds(0);

    // Nine-figure prices differing by 2e-8 (17 significant digits): centered
    // two-pass variance resolves 1e-8 without catastrophic cancellation.
    {
        const std::vector<types::Bar> tight = {
            Vb(0, "100000000.00000001", "100000000.00000001",
               "100000000.00000001", "1000000"),
            Vb(60, "100000000.00000003", "100000000.00000003",
               "100000000.00000003", "1000000"),
        };
        const auto vwap = SessionVwap(tight, open);
        ASSERT_TRUE(vwap);
        EXPECT_EQ(vwap->middle, D("100000000.00000002"));
        EXPECT_EQ(vwap->deviation, D("0.00000001"));
        EXPECT_EQ(vwap->upper, D("100000000.00000004"));
        EXPECT_EQ(vwap->lower, D("100000000"));
        EXPECT_EQ(vwap->upper - vwap->middle, vwap->middle - vwap->lower);
    }

    // 100,000 bars combining 12-figure prices and SHIB-scale trillion volumes
    // with fractional ticks.
    {
        const std::array<types::Bar, 4> cycle = {
            Vb(0, "500000000200.25", "500000000000.25", "500000000100.25",
               "10000000000000.25"),
            Vb(0, "500000000500.75", "500000000100.75", "500000000300.75",
               "30000000000000.75"),
            Vb(0, "500000000600.25", "500000000400.25", "500000000500.25",
               "30000000000000.75"),
            Vb(0, "500000000900.75", "500000000500.75", "500000000700.75",
               "10000000000000.25"),
        };
        std::vector<types::Bar> bars;
        bars.reserve(100'000);
        for (int i = 0; i < 100'000; ++i) {
            types::Bar bar = cycle[static_cast<std::size_t>(i % 4)];
            bar.open_time = types::FromEpochSeconds(i);
            bars.push_back(bar);
        }
        const auto vwap = SessionVwap(bars, open);
        ASSERT_TRUE(vwap);
        EXPECT_EQ(vwap->middle, D("500000000400.5"));
        ExpectNear(vwap->deviation, "173.20526118");
        ExpectNear(vwap->upper, "500000000746.9105224", "0.0000001");
        ExpectNear(vwap->lower, "500000000054.0894776", "0.0000001");
        EXPECT_EQ(vwap->upper - vwap->middle, vwap->middle - vwap->lower);
        EXPECT_EQ(vwap->volume, D("2000000000000050000"));
    }

    // 100,000 bars combining sub-cent 8-decimal prices and trillion volumes.
    {
        const std::array<types::Bar, 4> cycle = {
            Vb(0, "0.00001250", "0.00001220", "0.00001235", "12500000000000.5"),
            Vb(0, "0.00001290", "0.00001260", "0.00001275", "37500000000001.5"),
            Vb(0, "0.00001330", "0.00001300", "0.00001315", "37500000000001.5"),
            Vb(0, "0.00001370", "0.00001340", "0.00001355", "12500000000000.5"),
        };
        std::vector<types::Bar> bars;
        bars.reserve(100'000);
        for (int i = 0; i < 100'000; ++i) {
            types::Bar bar = cycle[static_cast<std::size_t>(i % 4)];
            bar.open_time = types::FromEpochSeconds(i);
            bars.push_back(bar);
        }
        const auto vwap = SessionVwap(bars, open);
        ASSERT_TRUE(vwap);
        EXPECT_EQ(vwap->middle, D("0.00001295"));
        EXPECT_EQ(vwap->deviation, D("0.00000035"));
        EXPECT_EQ(vwap->upper, D("0.00001364"));
        EXPECT_EQ(vwap->lower, D("0.00001226"));
        EXPECT_EQ(vwap->upper - vwap->middle, vwap->middle - vwap->lower);
        EXPECT_EQ(vwap->volume, D("2500000000000100000"));
    }

    // 100,000 bars at 18-decimal tiny prices (around 1.23e-8, std dev 1e-9)
    // and trillion volumes: unrounded_deviation keeps all 18 places so a
    // wide multiplier resolves the exact 1e-4 band offset.
    {
        const std::array<types::Bar, 2> cycle = {
            Vb(0, "0.000000011345678901", "0.000000011345678901",
               "0.000000011345678901", "10000000000001"),
            Vb(0, "0.000000013345678901", "0.000000013345678901",
               "0.000000013345678901", "10000000000001"),
        };
        std::vector<types::Bar> bars;
        bars.reserve(100'000);
        for (int i = 0; i < 100'000; ++i) {
            types::Bar bar = cycle[static_cast<std::size_t>(i % 2)];
            bar.open_time = types::FromEpochSeconds(i);
            bars.push_back(bar);
        }
        const auto vwap = SessionVwap(bars, open, D("100000"));
        ASSERT_TRUE(vwap);
        EXPECT_EQ(vwap->middle, D("0.00000001"));
        EXPECT_EQ(vwap->deviation, D("0"));
        EXPECT_EQ(vwap->upper, D("0.00010001"));
        EXPECT_EQ(vwap->lower, D("-0.00009999"));
        EXPECT_EQ(vwap->volume, D("1000000000000100000"));
    }

    // Mixed scale-18 dust bar + 100,000 12-figure trillion-volume bars:
    // exact stack multi-word accumulation avoids all scale-drop loss.
    {
        std::vector<types::Bar> bars;
        bars.reserve(100'001);
        bars.push_back(Vb(0, "0.000000000000000001", "0.000000000000000001",
                          "0.000000000000000001", "0.000000000000000001"));
        for (int i = 0; i < 100'000; ++i) {
            const char* p = (i % 2 == 0) ? "500000000100" : "500000000700";
            bars.push_back(Vb(i + 1, p, p, p, "10000000000001"));
        }
        const auto vwap = SessionVwap(bars, open);
        ASSERT_TRUE(vwap);
        ExpectNear(vwap->middle, "500000000400", "0.0000001");
        ExpectNear(vwap->deviation, "300");
        ExpectNear(vwap->upper, "500000001000", "0.0000001");
        ExpectNear(vwap->lower, "499999999800", "0.0000001");
        EXPECT_EQ(vwap->upper - vwap->middle, vwap->middle - vwap->lower);
        EXPECT_EQ(vwap->volume, D("1000000000000100000"));
    }

    // Permutation invariance across extreme whale-volume + small-volume
    // huge-price outlier + 1e-18 dust combinations: forward, reversed and
    // rotated bar orderings produce identical exact rational bands.
    {
        const auto restamp = [](std::vector<types::Bar> bars) {
            for (std::size_t i = 0; i < bars.size(); ++i) {
                bars[i].open_time =
                    types::FromEpochSeconds(static_cast<std::int64_t>(i));
            }
            return bars;
        };

        const std::vector<types::Bar> whale_outlier = restamp({
            Vb(0, "100", "100", "100", "100000000000000"),
            Vb(0, "101", "101", "101", "99999999999999"),
            Vb(0, "1000000000000000000", "1000000000000000000",
               "1000000000000000000", "0.0001"),
            Vb(0, "0.100000000000000001", "0.100000000000000001",
               "0.100000000000000001", "0.000000000000000001"),
        });
        std::vector<types::Bar> reversed = whale_outlier;
        std::ranges::reverse(reversed);
        reversed = restamp(std::move(reversed));

        const auto fwd = SessionVwap(whale_outlier, open);
        const auto rev = SessionVwap(reversed, open);
        ASSERT_TRUE(fwd);
        ASSERT_TRUE(rev);
        EXPECT_EQ(fwd->middle, D("101"));
        EXPECT_EQ(fwd->deviation, D("707106781.18654922"));
        EXPECT_EQ(fwd->upper, D("1414213663.37309844"));
        EXPECT_EQ(fwd->lower, D("-1414213461.37309844"));
        EXPECT_EQ(fwd->volume, D("199999999999999.0001"));
        EXPECT_EQ(rev->middle, fwd->middle);
        EXPECT_EQ(rev->deviation, fwd->deviation);
        EXPECT_EQ(rev->upper, fwd->upper);
        EXPECT_EQ(rev->lower, fwd->lower);
        EXPECT_EQ(rev->volume, fwd->volume);

        std::vector<types::Bar> mixed8 = restamp({
            Vb(0, "100.25", "99.75", "100.00", "100000000000000"),
            Vb(0, "101.50", "100.50", "101.00", "99999999999999"),
            Vb(0, "1000000000", "1000000000", "1000000000", "0.0001"),
            Vb(0, "100000000000000000", "100000000000000000",
               "100000000000000000", "0.0001"),
            Vb(0, "0.000000012345678901", "0.000000012345678901",
               "0.000000012345678901", "1234567.89012345"),
            Vb(0, "65432.10", "65400.20", "65418.00", "0.00004321"),
            Vb(0, "0.000000000000000001", "0.000000000000000001",
               "0.000000000000000001", "0.000000000000000001"),
            Vb(0, "140000000", "139500000", "139750000", "42.125"),
        });
        const auto m8_fwd = SessionVwap(mixed8, open);
        ASSERT_TRUE(m8_fwd);
        EXPECT_EQ(m8_fwd->middle, D("100.55002881"));
        EXPECT_EQ(m8_fwd->deviation, D("70710677.90043367"));
        EXPECT_EQ(m8_fwd->upper, D("141421456.35089616"));
        EXPECT_EQ(m8_fwd->lower, D("-141421255.25083854"));
        EXPECT_EQ(m8_fwd->volume, D("200000001234609.0154"));

        std::vector<types::Bar> m8_rev = mixed8;
        std::ranges::reverse(m8_rev);
        m8_rev = restamp(std::move(m8_rev));
        const auto rev8 = SessionVwap(m8_rev, open);
        ASSERT_TRUE(rev8);
        EXPECT_EQ(rev8->middle, m8_fwd->middle);
        EXPECT_EQ(rev8->deviation, m8_fwd->deviation);
        EXPECT_EQ(rev8->upper, m8_fwd->upper);
        EXPECT_EQ(rev8->lower, m8_fwd->lower);
        EXPECT_EQ(rev8->volume, m8_fwd->volume);

        for (std::size_t shift = 1; shift < mixed8.size(); ++shift) {
            std::vector<types::Bar> rotated = mixed8;
            std::ranges::rotate(
                rotated, rotated.begin() + static_cast<std::ptrdiff_t>(shift));
            rotated = restamp(std::move(rotated));
            const auto rot = SessionVwap(rotated, open);
            ASSERT_TRUE(rot);
            EXPECT_EQ(rot->middle, m8_fwd->middle);
            EXPECT_EQ(rot->deviation, m8_fwd->deviation);
            EXPECT_EQ(rot->upper, m8_fwd->upper);
            EXPECT_EQ(rot->lower, m8_fwd->lower);
            EXPECT_EQ(rot->volume, m8_fwd->volume);
        }
    }

    // Extreme `width` where `middle +/- width * deviation` exceeds INT64_MAX
    // answers nullopt cleanly without throwing.
    {
        const types::Decimal huge_width =
            types::Decimal::FromInt(3'000'000'000'000'000'000LL);
        const std::vector<types::Bar> pos_pair = {
            Vb(0, "100", "100", "100", "1"),
            Vb(60, "110", "110", "110", "1"),
        };
        EXPECT_FALSE(SessionVwap(pos_pair, open, huge_width));
        const std::vector<types::Bar> neg_pair = {
            Vb(0, "-100", "-100", "-100", "1"),
            Vb(60, "-110", "-110", "-110", "1"),
        };
        EXPECT_FALSE(SessionVwap(neg_pair, open, huge_width));
    }

    // A session whose total volume exceeds INT64_MAX cannot fit in Decimal and
    // answers nullopt cleanly rather than overflowing.
    {
        const std::vector<types::Bar> unrepresentable_vol = {
            Vb(0, "10", "10", "10", "6000000000000000000"),
            Vb(60, "12", "12", "12", "6000000000000000000"),
        };
        EXPECT_FALSE(SessionVwap(unrepresentable_vol, open));
    }
}

// Bars from {high, low, close}.
std::vector<types::Bar> Hlc(
    std::initializer_list<std::array<const char*, 3>> bars) {
    std::vector<types::Bar> out;
    for (const auto& [high, low, close] : bars) {
        out.push_back(B(high, low, close));
    }
    return out;
}

TEST(Indicators, PriceScales) {
    // The working precision follows the prices: a tiny price keeps its
    // significant digits and a nine-figure one does not overflow. Each is
    // checked against the exact computation.
    {
        // BTC/USDT-like, around 65,000 with cent ticks.
        const auto bars = Hlc({{"65001.45", "64998.21", "64998.37"},
                               {"64998.67", "64996.72", "64997.98"},
                               {"65000.78", "64997.01", "64999.58"},
                               {"64999.82", "64997.48", "64998.72"},
                               {"64999.71", "64994.91", "64996.01"},
                               {"64997.15", "64992.35", "64993.03"},
                               {"64993.29", "64991.56", "64992.37"},
                               {"64992.42", "64989.62", "64989.68"},
                               {"64992.24", "64988.71", "64992.22"},
                               {"64993.30", "64991.36", "64991.43"},
                               {"64994.39", "64990.31", "64993.83"},
                               {"64997.31", "64993.24", "64995.90"},
                               {"64997.02", "64995.34", "64996.43"},
                               {"64998.87", "64996.38", "64998.13"},
                               {"65000.81", "64997.88", "64999.39"},
                               {"65000.14", "64997.99", "64998.29"},
                               {"64999.97", "64997.21", "64998.69"},
                               {"65001.36", "64997.92", "65000.88"},
                               {"65002.38", "64999.51", "65000.78"},
                               {"65003.95", "64999.28", "65002.95"},
                               {"65004.17", "64999.68", "65000.30"},
                               {"65002.49", "64999.86", "65001.43"},
                               {"65003.58", "65000.48", "65002.18"},
                               {"65003.30", "64998.76", "65000.06"},
                               {"65000.47", "64996.83", "64998.16"},
                               {"65000.12", "64996.91", "64999.18"},
                               {"65000.38", "64996.37", "64996.48"},
                               {"64998.11", "64995.48", "64996.63"},
                               {"64997.06", "64994.09", "64995.37"},
                               {"64995.40", "64994.18", "64994.69"},
                               {"64998.61", "64994.10", "64997.21"},
                               {"64999.66", "64996.33", "64998.35"},
                               {"65002.16", "64997.18", "65001.26"},
                               {"65002.66", "65001.00", "65001.01"},
                               {"65003.24", "65000.68", "65001.93"},
                               {"65005.67", "65001.41", "65004.24"},
                               {"65005.74", "65003.01", "65005.60"},
                               {"65007.78", "65004.19", "65006.33"},
                               {"65007.62", "65004.32", "65005.37"},
                               {"65008.24", "65004.31", "65007.33"}});
        ExpectNear(Ema(bars, 10), "65003.55822196");
        ExpectNear(Rsi(bars), "66.42720990");
        ExpectNear(Atr(bars), "3.30195531");
        const auto macd = Macd(bars);
        ASSERT_TRUE(macd);
        ExpectNear(macd->line, "2.47872611");
        const auto kc = Keltner(bars);
        ASSERT_TRUE(kc);
        ExpectNear(kc->upper, "65008.07605617");
        ExpectNear(kc->lower, "64994.74567789");
        const auto adx = Adx(bars);
        ASSERT_TRUE(adx);
        ExpectNear(adx->adx, "22.77006695");
        ExpectNear(adx->plus_di, "25.10627748");
        ExpectNear(adx->minus_di, "8.86538489");
        const auto st = Supertrend(bars);
        ASSERT_TRUE(st);
        EXPECT_TRUE(st->bullish);
        ExpectNear(st->value, "64996.27721629");
        auto vbars = bars;
        for (std::size_t i = 0; i < vbars.size(); ++i) {
            vbars[i].open_time =
                types::FromEpochSeconds(static_cast<std::int64_t>(i) * 60);
            const auto whole = static_cast<std::int64_t>(12 + (i * 7) % 19);
            const auto milli = static_cast<std::int64_t>((i * 137) % 1000);
            vbars[i].volume = types::Decimal(whole * 1000 + milli, 3);
        }
        const auto vwap = SessionVwap(vbars, types::FromEpochSeconds(0));
        ASSERT_TRUE(vwap);
        ExpectNear(vwap->middle, "64998.46561761");
        ExpectNear(vwap->upper, "65006.37913592");
        ExpectNear(vwap->lower, "64990.55209930");
        ExpectNear(vwap->deviation, "3.95675915");
        EXPECT_EQ(vwap->volume, D("847.86"));
    }
    {
        // SHIB-like, around 0.00001 with 1e-8 ticks.
        const auto bars = Hlc({{"0.00001260", "0.00001232", "0.00001259"},
                               {"0.00001270", "0.00001229", "0.00001234"},
                               {"0.00001260", "0.00001226", "0.00001251"},
                               {"0.00001265", "0.00001250", "0.00001259"},
                               {"0.00001271", "0.00001246", "0.00001266"},
                               {"0.00001288", "0.00001255", "0.00001276"},
                               {"0.00001294", "0.00001268", "0.00001280"},
                               {"0.00001308", "0.00001280", "0.00001307"},
                               {"0.00001321", "0.00001290", "0.00001300"},
                               {"0.00001340", "0.00001287", "0.00001328"},
                               {"0.00001360", "0.00001323", "0.00001355"},
                               {"0.00001362", "0.00001340", "0.00001340"},
                               {"0.00001350", "0.00001316", "0.00001321"},
                               {"0.00001332", "0.00001294", "0.00001299"},
                               {"0.00001340", "0.00001286", "0.00001326"},
                               {"0.00001354", "0.00001315", "0.00001343"},
                               {"0.00001357", "0.00001331", "0.00001336"},
                               {"0.00001366", "0.00001322", "0.00001354"},
                               {"0.00001372", "0.00001339", "0.00001365"},
                               {"0.00001380", "0.00001341", "0.00001352"},
                               {"0.00001378", "0.00001338", "0.00001364"},
                               {"0.00001378", "0.00001341", "0.00001356"},
                               {"0.00001375", "0.00001346", "0.00001368"},
                               {"0.00001395", "0.00001360", "0.00001390"},
                               {"0.00001424", "0.00001381", "0.00001409"},
                               {"0.00001422", "0.00001389", "0.00001398"},
                               {"0.00001420", "0.00001383", "0.00001414"},
                               {"0.00001427", "0.00001412", "0.00001416"},
                               {"0.00001446", "0.00001416", "0.00001436"},
                               {"0.00001470", "0.00001433", "0.00001464"},
                               {"0.00001465", "0.00001429", "0.00001437"},
                               {"0.00001451", "0.00001434", "0.00001444"},
                               {"0.00001466", "0.00001436", "0.00001462"},
                               {"0.00001468", "0.00001446", "0.00001447"},
                               {"0.00001448", "0.00001443", "0.00001444"},
                               {"0.00001455", "0.00001432", "0.00001437"},
                               {"0.00001437", "0.00001420", "0.00001422"},
                               {"0.00001424", "0.00001399", "0.00001399"},
                               {"0.00001399", "0.00001360", "0.00001371"},
                               {"0.00001375", "0.00001352", "0.00001357"}});
        ExpectNear(Ema(bars, 10), "0.00001405");
        ExpectNear(Rsi(bars), "43.13340987");
        ExpectNear(Atr(bars), "0.00000029");
        const auto macd = Macd(bars);
        ASSERT_TRUE(macd);
        ExpectNear(macd->line, "0.00000019");
        const auto kc = Keltner(bars);
        ASSERT_TRUE(kc);
        ExpectNear(kc->upper, "0.00001453");
        ExpectNear(kc->lower, "0.00001343");
        const auto adx = Adx(bars);
        ASSERT_TRUE(adx);
        ExpectNear(adx->adx, "47.47262788");
        ExpectNear(adx->plus_di, "18.04164529");
        ExpectNear(adx->minus_di, "23.74264406");
        const auto st = Supertrend(bars);
        ASSERT_TRUE(st);
        EXPECT_FALSE(st->bullish);
        ExpectNear(st->value, "0.00001446");
        auto vbars = bars;
        for (std::size_t i = 0; i < vbars.size(); ++i) {
            vbars[i].open_time =
                types::FromEpochSeconds(static_cast<std::int64_t>(i) * 60);
            const auto trillions =
                static_cast<std::int64_t>(5 + (i * 11) % 20) *
                1'000'000'000'000LL;
            const auto cents = static_cast<std::int64_t>((i * 73) % 100);
            vbars[i].volume = types::Decimal(trillions * 100 + cents, 2);
        }
        const auto vwap = SessionVwap(vbars, types::FromEpochSeconds(0));
        ASSERT_TRUE(vwap);
        ExpectNear(vwap->middle, "0.00001362");
        ExpectNear(vwap->upper, "0.00001487");
        ExpectNear(vwap->lower, "0.00001237");
        ExpectNear(vwap->deviation, "0.00000062");
        EXPECT_EQ(vwap->volume, D("580000000000019.4"));
    }
    {
        // BTC/KRW-like, around 140,000,000 with 1,000 ticks: good to about
        // 1e-7 at nine figures.
        const auto bars = Hlc({{"140139000", "139910000", "139943000"},
                               {"140142000", "139795000", "140021000"},
                               {"140024000", "139668000", "139788000"},
                               {"139929000", "139694000", "139753000"},
                               {"139873000", "139511000", "139649000"},
                               {"140032000", "139548000", "139911000"},
                               {"139970000", "139727000", "139765000"},
                               {"140099000", "139762000", "140000000"},
                               {"140040000", "139755000", "139765000"},
                               {"139780000", "139697000", "139773000"},
                               {"140056000", "139664000", "139957000"},
                               {"140208000", "139844000", "140061000"},
                               {"140154000", "139874000", "139898000"},
                               {"139932000", "139508000", "139634000"},
                               {"139700000", "139445000", "139556000"},
                               {"139671000", "139427000", "139564000"},
                               {"139805000", "139475000", "139659000"},
                               {"140054000", "139555000", "139905000"},
                               {"140262000", "139819000", "140203000"},
                               {"140274000", "139891000", "139932000"},
                               {"140104000", "139786000", "139966000"},
                               {"140274000", "139912000", "140248000"},
                               {"140603000", "140176000", "140535000"},
                               {"140551000", "140239000", "140362000"},
                               {"140579000", "140274000", "140557000"},
                               {"140662000", "140287000", "140325000"},
                               {"140400000", "139936000", "140045000"},
                               {"140200000", "140034000", "140170000"},
                               {"140266000", "139766000", "139916000"},
                               {"140095000", "139845000", "139954000"},
                               {"140231000", "139945000", "140171000"},
                               {"140189000", "140152000", "140188000"},
                               {"140325000", "139990000", "139998000"},
                               {"140102000", "139826000", "139900000"},
                               {"139939000", "139859000", "139869000"},
                               {"139996000", "139777000", "139916000"},
                               {"140012000", "139661000", "139757000"},
                               {"140061000", "139659000", "139928000"},
                               {"140226000", "139799000", "140200000"},
                               {"140310000", "140117000", "140177000"}});
        ExpectNear(Ema(bars, 10), "140033399.89276030", "0.0000001");
        ExpectNear(Rsi(bars), "53.81834567");
        ExpectNear(Atr(bars), "304576.67633517", "0.0000001");
        const auto macd = Macd(bars);
        ASSERT_TRUE(macd);
        ExpectNear(macd->line, "41493.88754215", "0.0000001");
        const auto kc = Keltner(bars);
        ASSERT_TRUE(kc);
        ExpectNear(kc->upper, "140624226.37112436", "0.0000001");
        ExpectNear(kc->lower, "139428935.03174514", "0.0000001");
        const auto adx = Adx(bars);
        ASSERT_TRUE(adx);
        ExpectNear(adx->adx, "15.05613797");
        ExpectNear(adx->plus_di, "17.77704008");
        ExpectNear(adx->minus_di, "18.31077324");
        const auto st = Supertrend(bars);
        ASSERT_TRUE(st);
        EXPECT_TRUE(st->bullish);
        ExpectNear(st->value, "139430690.98656753", "0.0000001");
        auto vbars = bars;
        for (std::size_t i = 0; i < vbars.size(); ++i) {
            vbars[i].open_time =
                types::FromEpochSeconds(static_cast<std::int64_t>(i) * 60);
            const auto whole = static_cast<std::int64_t>(1 + (i * 5) % 17);
            const auto sats = static_cast<std::int64_t>((i * 9973) % 100000000);
            vbars[i].volume = types::Decimal(whole * 100'000'000LL + sats, 8);
        }
        const auto vwap = SessionVwap(vbars, types::FromEpochSeconds(0));
        ASSERT_TRUE(vwap);
        ExpectNear(vwap->middle, "139960893.00647372");
        ExpectNear(vwap->upper, "140382161.27387045");
        ExpectNear(vwap->lower, "139539624.73907699");
        ExpectNear(vwap->deviation, "210634.13369836");
        EXPECT_EQ(vwap->volume, D("353.0777894"));
    }
    {
        // Twelve-figure prices with fractional ticks: midpoint and band math
        // stay inside 128-bit intermediates without overflowing int64.
        const auto bars =
            Hlc({{"500000000000.25", "499999999000.75", "499999999500.50"},
                 {"500000001000.75", "499999999500.25", "500000000500.50"},
                 {"500000002000.25", "500000000000.75", "500000001500.50"},
                 {"500000003000.75", "500000001000.25", "500000002500.50"}});
        EXPECT_TRUE(Keltner(bars, 2, 2));
        const auto adx = Adx(bars, 2);
        ASSERT_TRUE(adx);
        EXPECT_EQ(adx->adx, D("100"));
        const auto st = Supertrend(bars, 2, D("3"));
        ASSERT_TRUE(st);
        EXPECT_FALSE(st->bullish);
        EXPECT_EQ(st->value, D("500000006250.5"));
        EXPECT_EQ(st->lower, D("499999996374.75"));
        auto vbars = bars;
        for (std::size_t i = 0; i < vbars.size(); ++i) {
            vbars[i].open_time =
                types::FromEpochSeconds(static_cast<std::int64_t>(i) * 60);
            vbars[i].volume = types::Decimal::FromInt(
                static_cast<std::int64_t>(i + 1) * 1'000'000'000'000LL);
        }
        const auto vwap = SessionVwap(vbars, types::FromEpochSeconds(0));
        ASSERT_TRUE(vwap);
        ExpectNear(vwap->middle, "500000001233.8333333", "0.0000001");
        ExpectNear(vwap->upper, "500000003036.3007779", "0.0000001");
        ExpectNear(vwap->lower, "499999999431.3658887", "0.0000001");
        ExpectNear(vwap->deviation, "901.23372231");
        EXPECT_EQ(vwap->upper - vwap->middle, vwap->middle - vwap->lower);
        EXPECT_EQ(vwap->volume, D("10000000000000"));
    }
}

TEST(Indicators, RsiLargeMoves) {
    // A 10,000 move (BTC on daily bars) once overflowed the ratio.
    EXPECT_EQ(Rsi(Closes({"50000", "60000"}), 1), D("100"));
    EXPECT_EQ(Rsi(Closes({"60000", "50000"}), 1), D("0"));
    // Gains seeded (10,000 + 0) / 2, losses (0 + 5,000) / 2.
    EXPECT_EQ(Rsi(Closes({"50000", "60000", "55000"}), 2), D("66.66666667"));
    EXPECT_EQ(Rsi(Closes({"100000000", "150000000", "125000000"}), 2),
              D("66.66666667"));
}

TEST(Indicators, PeriodOne) {
    // Period 1 is the newest value alone.
    EXPECT_EQ(Rsi(Closes({"1", "2", "1"}), 1), D("0"));
    EXPECT_EQ(Rsi(Closes({"1", "2"}), 1), D("100"));
    const std::vector<types::Bar> bars = {B("10", "10", "10"),
                                          B("14", "12", "13")};
    EXPECT_EQ(Atr(bars, 1), D("4"));
    const auto bands = Bollinger(bars, 1);
    ASSERT_TRUE(bands);
    EXPECT_EQ(bands->deviation, D("0"));
    EXPECT_EQ(bands->upper, D("13"));
    EXPECT_EQ(bands->lower, D("13"));
    const auto kc = Keltner(bars, 1, 1);
    ASSERT_TRUE(kc);
    EXPECT_EQ(kc->middle, D("13"));
    EXPECT_EQ(kc->upper, D("21"));
    EXPECT_EQ(kc->lower, D("5"));
    const auto adx = Adx(bars, 1);
    ASSERT_TRUE(adx);
    EXPECT_EQ(adx->adx, D("100"));
    EXPECT_EQ(adx->plus_di, D("100"));
    EXPECT_EQ(adx->minus_di, D("0"));
    const auto st = Supertrend(bars, 1, D("2"));
    ASSERT_TRUE(st);
    EXPECT_FALSE(st->bullish);
    EXPECT_EQ(st->value, D("21"));
}

TEST(Indicators, BollingerHugeDeviation) {
    // Squares of 20,000,000 deviations take the square root's reduced
    // precision: sqrt(2e14) = 14142135.623730950...
    const auto bands = Bollinger(
        Closes({"100000000", "120000000", "80000000", "100000000"}), 4);
    ASSERT_TRUE(bands);
    EXPECT_EQ(bands->deviation, D("14142135.62373095"));
    EXPECT_EQ(bands->upper - bands->middle, D("28284271.2474619"));
}

TEST(Indicators, WindowLimits) {
    const auto bars = Closes({"1", "2", "3", "4", "5", "6", "7", "8"});
    // back equal to what is left over still answers; one more does not.
    EXPECT_TRUE(Rsi(bars, 2, 5));
    EXPECT_FALSE(Rsi(bars, 2, 6));
    EXPECT_TRUE(Bollinger(bars, 4, D("1"), 4));
    EXPECT_FALSE(Bollinger(bars, 4, D("1"), 5));
    EXPECT_TRUE(Keltner(bars, 3, 2, D("2"), 5));
    EXPECT_FALSE(Keltner(bars, 3, 2, D("2"), 6));
    EXPECT_TRUE(Adx(bars, 3, 2));
    EXPECT_FALSE(Adx(bars, 3, 3));
    EXPECT_TRUE(Supertrend(bars, 2, D("3"), 5));
    EXPECT_FALSE(Supertrend(bars, 2, D("3"), 6));
    // Enough bars for the slow EMA but not for the signal after it.
    EXPECT_FALSE(Macd(Closes({"1", "2", "3", "4"}), 2, 3, 3));
    // Huge periods and backs answer nullopt rather than wrapping.
    constexpr auto kHuge = std::numeric_limits<std::size_t>::max();
    EXPECT_FALSE(Sma(bars, 2, kHuge - 1));
    EXPECT_FALSE(Ema(bars, 2, kHuge - 1));
    EXPECT_FALSE(Rsi(bars, kHuge));
    EXPECT_FALSE(Atr(bars, kHuge, 1));
    EXPECT_FALSE(Bollinger(bars, kHuge));
    EXPECT_FALSE(Keltner(bars, kHuge, 2));
    EXPECT_FALSE(Keltner(bars, 2, kHuge));
    EXPECT_FALSE(Keltner(bars, 2, 2, D("2"), kHuge - 1));
    EXPECT_FALSE(Adx(bars, kHuge));
    EXPECT_FALSE(Adx(bars, (kHuge / 2) + 1));  // 2 * period would wrap
    EXPECT_FALSE(Adx(bars, 2, kHuge - 1));
    EXPECT_FALSE(Supertrend(bars, kHuge));
    EXPECT_FALSE(Supertrend(bars, 2, D("3"), kHuge - 1));
    EXPECT_FALSE(Macd(bars, 2, 3, kHuge));
    EXPECT_FALSE(Macd(bars, 2, kHuge, 2));
    auto timed = bars;
    for (std::size_t i = 0; i < timed.size(); ++i) {
        timed[i].open_time =
            types::FromEpochSeconds(static_cast<std::int64_t>(i) * 60);
        timed[i].volume = D("1");
    }
    EXPECT_TRUE(SessionVwap(timed, types::FromEpochSeconds(0), D("2"), 7));
    EXPECT_FALSE(SessionVwap(timed, types::FromEpochSeconds(0), D("2"), 8));
    EXPECT_FALSE(SessionVwap(timed, types::FromEpochSeconds(0), D("2"), kHuge));
}

}  // namespace
}  // namespace kestrel::strategy
