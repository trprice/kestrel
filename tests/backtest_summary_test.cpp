#include "kestrel/backtest/summary.hpp"

#include <algorithm>

#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using backtest::SummaryBuilder;
using kestrel::testing::D;
using types::ErrorCategory;
using types::Side;

constexpr const char* kZec = "ZEC/USDT";
constexpr const char* kBtc = "BTC/USDT";

types::Timestamp At(int seconds) { return types::FromEpochSeconds(seconds); }

std::vector<types::Balance> Balances(const char* usdt, const char* zec) {
    return {{"USDT", D(usdt), D(usdt), D("0")},
            {"ZEC", D(zec), D(zec), D("0")}};
}

types::Fill FillOf(Side side, const char* qty, const char* price, int seconds,
                   const char* fee = "0", const char* fee_asset = "USDT",
                   types::Liquidity liquidity = types::Liquidity::kMaker) {
    types::Fill f;
    f.symbol = kZec;
    f.side = side;
    f.quantity = D(qty);
    f.price = D(price);
    f.fee = D(fee);
    f.fee_asset = fee_asset;
    f.liquidity = liquidity;
    f.time = At(seconds);
    return f;
}

// 1000 USDT and 1 ZEC, sampled every minute from time 0.
SummaryBuilder Builder(
    std::chrono::milliseconds interval = std::chrono::minutes(1)) {
    auto b = SummaryBuilder::Create(
        {kZec}, "USD", {{"USDT", D("1000")}, {"ZEC", D("1")}}, At(0), interval);
    if (!b) {
        throw std::runtime_error(b.error().ToString());
    }
    return std::move(*b);
}

TEST(BacktestSummaryTest, ValuesTheBalancesAndComparesWithHolding) {
    auto b = Builder();
    b.Observe(At(10), kZec, D("100"), Balances("1000", "1"));
    b.Observe(At(20), kZec, D("100"), Balances("900", "2"));  // bought 1 @ 100
    b.Observe(At(30), kZec, D("110"), Balances("900", "2"));
    auto s = b.Finish(At(40), {FillOf(Side::kBuy, "1", "100", 20)});
    ASSERT_OK(s);

    EXPECT_EQ(s->quote_asset, "USDT");
    EXPECT_EQ(s->start_time, At(10));
    EXPECT_EQ(s->start_equity, D("1100"));
    EXPECT_EQ(s->end_equity, D("1120"));   // 900 + 2 * 110
    EXPECT_EQ(s->hold_equity, D("1110"));  // 1000 + 1 * 110
    EXPECT_EQ(s->return_fraction, D("0.01818182"));
    EXPECT_EQ(s->realized, D("0"));
    EXPECT_EQ(s->unrealized, D("20"));
    EXPECT_EQ(s->fills, 1u);
    EXPECT_EQ(s->buys, 1u);
    EXPECT_EQ(s->volume, D("100"));
    ASSERT_EQ(s->symbols.size(), 1u);
    EXPECT_EQ(s->symbols[0].first_mark, D("100"));
    EXPECT_EQ(s->symbols[0].last_mark, D("110"));
    EXPECT_EQ(s->symbols[0].min_held, D("1"));
    EXPECT_EQ(s->symbols[0].max_held, D("2"));
    EXPECT_EQ(s->symbols[0].end_held, D("2"));
}

TEST(BacktestSummaryTest, CountsACoveringBuyAsAClosingFill) {
    auto created = SummaryBuilder::Create({kZec}, "USD", {{"USDT", D("1000")}},
                                          At(0), std::chrono::minutes(1));
    ASSERT_OK(created);
    auto& b = *created;
    b.Observe(At(10), kZec, D("100"), Balances("1000", "0"));
    b.Observe(At(20), kZec, D("100"), Balances("1100", "-1"));
    b.Observe(At(30), kZec, D("90"), Balances("1010", "0"));
    auto s = b.Finish(At(40), {FillOf(Side::kSell, "1", "100", 20),
                               FillOf(Side::kBuy, "1", "90", 30)});
    ASSERT_OK(s);
    EXPECT_EQ(s->closing_fills, 1u);  // the cover, not the short sale
    EXPECT_EQ(s->winning_fills, 1u);
    EXPECT_EQ(s->realized, D("10"));
    EXPECT_EQ(s->end_equity, D("1010"));
}

TEST(BacktestSummaryTest,
     CountsWinningSellsWithTheStartingHoldingAtItsFirstMark) {
    auto b = Builder();
    b.Observe(At(10), kZec, D("100"), Balances("1000", "1"));
    b.Observe(At(20), kZec, D("100"), Balances("900", "2"));
    b.Observe(At(30), kZec, D("105"), Balances("1005", "1"));
    b.Observe(At(40), kZec, D("95"), Balances("1100", "0"));
    auto s = b.Finish(At(50), {FillOf(Side::kBuy, "1", "100", 20),
                               // Both lots cost 100, so 105 wins and 95 loses.
                               FillOf(Side::kSell, "1", "105", 30),
                               FillOf(Side::kSell, "1", "95", 40, "0.001",
                                      "ZEC", types::Liquidity::kTaker)});
    ASSERT_OK(s);
    EXPECT_EQ(s->closing_fills, 2u);
    EXPECT_EQ(s->winning_fills, 1u);
    EXPECT_EQ(s->maker_fills, 2u);
    EXPECT_EQ(s->taker_fills, 1u);
    EXPECT_EQ(s->fees, D("0.095"));       // 0.001 ZEC at 95
    EXPECT_EQ(s->realized, D("-0.095"));  // +5 - 5 - fee
    EXPECT_EQ(s->end_equity, D("1100"));
    EXPECT_EQ(s->unrealized, s->end_equity - s->start_equity - s->realized);
}

TEST(BacktestSummaryTest, ASellOfNothingHeldIsNotAClosingSell) {
    auto b = SummaryBuilder::Create({kZec}, "USD", {{"USDT", D("1000")}}, At(0),
                                    std::chrono::minutes(1));
    ASSERT_OK(b);
    b->Observe(At(10), kZec, D("100"),
               {{"USDT", D("1000"), D("1000"), D("0")}});
    auto s = b->Finish(At(20), {FillOf(Side::kSell, "1", "100", 15)});
    ASSERT_OK(s);
    EXPECT_EQ(s->sells, 1u);
    EXPECT_EQ(s->closing_fills, 0u);
}

TEST(BacktestSummaryTest, MeasuresTheLargestFallFromAPeak) {
    auto b = Builder();
    b.Observe(At(10), kZec, D("100"), Balances("1000", "1"));  // 1100
    b.Observe(At(20), kZec, D("200"), Balances("1000", "1"));  // 1200, peak
    b.Observe(At(30), kZec, D("80"), Balances("1000", "1"));   // 1080
    b.Observe(At(40), kZec, D("150"), Balances("1000", "1"));  // 1150
    b.Observe(At(50), kZec, D("120"), Balances("1000", "1"));  // 1120
    auto s = b.Finish(At(60), {});
    ASSERT_OK(s);
    EXPECT_EQ(s->max_drawdown, D("120"));
    EXPECT_EQ(s->max_drawdown_fraction, D("0.1"));
    EXPECT_EQ(s->drawdown_peak_time, At(20));
    EXPECT_EQ(s->drawdown_trough_time, At(30));
}

TEST(BacktestSummaryTest, SamplesTheCurveEveryIntervalFromTheStart) {
    auto b = Builder();
    b.Observe(At(30), kZec, D("100"), Balances("1000", "1"));   // 1100
    b.Observe(At(130), kZec, D("110"), Balances("1000", "1"));  // 1110
    auto s = b.Finish(At(240), {});
    ASSERT_OK(s);

    std::vector<std::pair<types::Timestamp, types::Decimal>> got;
    for (const auto& p : s->curve) {
        got.emplace_back(p.time, p.equity);
    }
    const std::vector<std::pair<types::Timestamp, types::Decimal>> want = {
        {At(30), D("1100")},  {At(60), D("1100")},  {At(120), D("1100")},
        {At(180), D("1110")}, {At(240), D("1110")},
    };
    EXPECT_EQ(got, want);
    EXPECT_EQ(s->curve[3].hold_equity, D("1110"));
    EXPECT_EQ(s->curve[3].marks, std::vector<types::Decimal>{D("110")});
    EXPECT_EQ(s->curve[3].held, std::vector<types::Decimal>{D("1")});
}

TEST(BacktestSummaryTest, AZeroIntervalKeepsTheFirstAndLastPoints) {
    auto b = Builder(std::chrono::milliseconds(0));
    b.Observe(At(30), kZec, D("100"), Balances("1000", "1"));
    b.Observe(At(130), kZec, D("110"), Balances("1000", "1"));
    auto s = b.Finish(At(240), {});
    ASSERT_OK(s);
    ASSERT_EQ(s->curve.size(), 2u);
    EXPECT_EQ(s->curve[0].time, At(30));
    EXPECT_EQ(s->curve[1].time, At(240));
}

TEST(BacktestSummaryTest, WaitsUntilEveryBalanceHeldHasAPrice) {
    auto b = SummaryBuilder::Create(
        {kZec, kBtc}, "USD",
        {{"USDT", D("1000")}, {"ZEC", D("1")}, {"BTC", D("0.1")}}, At(0),
        std::chrono::minutes(1));
    ASSERT_OK(b);
    const std::vector<types::Balance> balances = {
        {"USDT", D("1000"), D("1000"), D("0")},
        {"ZEC", D("1"), D("1"), D("0")},
        {"BTC", D("0.1"), D("0.1"), D("0")}};
    b->Observe(At(10), kZec, D("100"), balances);  // BTC has no price yet
    b->Observe(At(20), kBtc, D("50000"), balances);
    auto s = b->Finish(At(30), {});
    ASSERT_OK(s);
    EXPECT_EQ(s->start_time, At(20));
    EXPECT_EQ(s->start_equity, D("6100"));
    EXPECT_EQ(s->curve.front().time, At(20));
}

TEST(BacktestSummaryTest, FailsWithoutAPriceForEveryBalanceHeld) {
    auto b = Builder();
    b.Observe(At(10), kZec, std::nullopt, Balances("1000", "1"));
    auto s = b.Finish(At(20), {});
    ASSERT_FALSE(s);
    EXPECT_EQ(s.error().category, ErrorCategory::kNotFound);
}

TEST(BacktestSummaryTest, RefusesWhatItCannotValue) {
    auto mixed = SummaryBuilder::Create({kZec, "ETH/BTC"}, "USD", {}, At(0),
                                        std::chrono::minutes(1));
    ASSERT_FALSE(mixed);
    EXPECT_EQ(mixed.error().category, ErrorCategory::kInvalidArgument);

    auto unpriced = SummaryBuilder::Create(
        {kZec}, "USD", {{"USDT", D("1000")}, {"BNB", D("1")}}, At(0),
        std::chrono::minutes(1));
    ASSERT_FALSE(unpriced);
    EXPECT_EQ(unpriced.error().category, ErrorCategory::kInvalidArgument);

    // An equity takes the default quote asset.
    EXPECT_TRUE(SummaryBuilder::Create({"AAPL"}, "USD", {{"USD", D("1000")}},
                                       At(0), std::chrono::minutes(1)));
}

TEST(BacktestSummaryTest, MarksOutEachFillAgainstTheMidAfterIt) {
    auto b = Builder();
    b.NoteFill(FillOf(Side::kBuy, "1", "99", 5));  // no mid yet
    b.Observe(At(10), kZec, D("100"), Balances("1000", "1"));
    b.NoteFill(FillOf(Side::kBuy, "1", "99", 20));
    b.Observe(At(20), kZec, D("98"), Balances("901", "2"));  // the buy's quote
    b.Observe(At(21), kZec, D("97"), Balances("901", "2"));
    b.Observe(At(80), kZec, D("102"), Balances("901", "2"));
    b.NoteFill(FillOf(Side::kSell, "1", "101", 350));
    b.Observe(At(350), kZec, D("102"), Balances("1002", "1"));
    auto s = b.Finish(At(400), {FillOf(Side::kBuy, "1", "99", 5),  // no mid yet
                                FillOf(Side::kBuy, "1", "99", 20),
                                FillOf(Side::kSell, "1", "101", 350)});
    ASSERT_OK(s);

    struct Want {
        std::optional<std::chrono::milliseconds> horizon;
        std::size_t fills;
        const char* pnl;
        const char* bps;
    };
    using std::chrono::milliseconds;
    using std::chrono::minutes;
    using std::chrono::seconds;
    // The buy at 99: the mid before it was 100 (+1), then 97 (-2), then 102
    // (+3). The sell at 101 against 102 is -1 throughout, and too near the
    // end for a minute's markout.
    const std::vector<Want> want = {
        {milliseconds(0), 2, "0", "0"}, {seconds(1), 2, "-3", "-150"},
        {seconds(10), 2, "-3", "-150"}, {minutes(1), 1, "3", "303.03"},
        {minutes(5), 1, "3", "303.03"}, {std::nullopt, 2, "2", "100"},
    };
    ASSERT_EQ(s->markouts.size(), want.size());
    for (std::size_t i = 0; i < want.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(s->markouts[i].horizon, want[i].horizon);
        EXPECT_EQ(s->markouts[i].fills, want[i].fills);
        EXPECT_EQ(s->markouts[i].pnl, D(want[i].pnl));
        EXPECT_EQ(s->markouts[i].bps, D(want[i].bps));
    }
}

TEST(BacktestSummaryTest, MarksOutFillsPassedOnlyAtFinishWithinWindow) {
    auto b = Builder();
    b.Observe(At(10), kZec, D("100"), Balances("1000", "1"));
    b.Observe(At(20), kZec, D("98"), Balances("901", "2"));
    b.Observe(At(21), kZec, D("97"), Balances("901", "2"));
    b.Observe(At(80), kZec, D("103"), Balances("901", "2"));
    auto s = b.Finish(At(100), {FillOf(Side::kBuy, "1", "99", 5),
                                FillOf(Side::kBuy, "1", "99", 20)});
    ASSERT_OK(s);
    ASSERT_EQ(s->markouts.size(), 6u);
    EXPECT_EQ(s->markouts[0].fills, 1u);
    EXPECT_EQ(s->markouts[0].pnl, D("1"));   // 100 - 99
    EXPECT_EQ(s->markouts[1].pnl, D("-2"));  // 97 - 99 at 1s
    EXPECT_EQ(s->markouts[2].pnl, D("-2"));  // 97 - 99 at 10s
    EXPECT_EQ(s->markouts[3].pnl, D("4"));   // 103 - 99 at 1m
    EXPECT_EQ(s->markouts[4].fills, 0u);     // 5m is past end
    EXPECT_EQ(s->markouts[5].pnl, D("4"));   // 103 - 99 at end
}

TEST(BacktestSummaryTest,
     SameTimestampMarksWaitUntilTimeStrictlyAdvancesPastEachHorizon) {
    auto created = SummaryBuilder::Create(
        {kBtc, kZec}, "USD", {{"USDT", D("10000")}}, At(0),
        std::chrono::milliseconds(0));
    ASSERT_OK(created);
    auto& b = *created;
    const std::vector<types::Balance> bal = {
        {"USDT", D("10000"), D("10000"), D("0")}};

    // Two marks at t=10 before the fill at t=20: the second (101) is the last
    // mark strictly before 20.
    b.Observe(At(10), kBtc, D("50000"), bal);
    b.Observe(At(10), kZec, D("100"), bal);
    b.Observe(At(10), kZec, D("101"), bal);

    types::Fill buy = FillOf(Side::kBuy, "2", "100", 20);
    buy.fill_id = "fill-1";
    b.NoteFill(buy);
    b.NoteFill(buy);  // duplicate fill_id is ignored

    // Marks at t=20 do not count as strictly before t=20.
    b.Observe(At(20), kZec, D("95"), bal);
    b.Observe(At(20), kZec, D("96"), bal);

    // At t=21 (exact 1s horizon for fill at 20), BTC is observed first, then
    // two ZEC marks arrive at the same millisecond: 1s must NOT finalize on
    // BTC's t=21 or ZEC's first t=21 mark, so ZEC's last mark at t=21 (104)
    // wins once time moves past 21.
    b.Observe(At(21), kBtc, D("50010"), bal);
    b.Observe(At(21), kZec, D("99"), bal);
    b.Observe(At(21), kZec, D("104"), bal);

    // At t=30 (exact 10s horizon), two marks arrive and no later Observe
    // happens before Finish(At(30)): Finish finalizes 10s with the last mark
    // at t=30 (106), leaves 1m/5m empty, and uses 106 for "end".
    b.Observe(At(30), kZec, D("102"), bal);
    b.Observe(At(30), kZec, D("106"), bal);

    auto s = b.Finish(At(30), {buy});
    ASSERT_OK(s);
    ASSERT_EQ(s->markouts.size(), 6u);
    EXPECT_EQ(s->markouts[0].fills, 1u);
    EXPECT_EQ(s->markouts[0].pnl, D("2"));   // (101 - 100) * 2
    EXPECT_EQ(s->markouts[1].pnl, D("8"));   // (104 - 100) * 2 at 1s
    EXPECT_EQ(s->markouts[2].pnl, D("12"));  // (106 - 100) * 2 at 10s
    EXPECT_EQ(s->markouts[3].fills, 0u);     // 1m > end
    EXPECT_EQ(s->markouts[4].fills, 0u);     // 5m > end
    EXPECT_EQ(s->markouts[5].pnl, D("12"));  // (106 - 100) * 2 at end
}

TEST(BacktestSummaryTest, QuietSymbolKeepsOneAnchorMarkAcrossLongSilence) {
    auto created = SummaryBuilder::Create(
        {kBtc, kZec}, "USD", {{"USDT", D("10000")}}, At(0),
        std::chrono::milliseconds(0));
    ASSERT_OK(created);
    auto& b = *created;
    const std::vector<types::Balance> bal = {
        {"USDT", D("10000"), D("10000"), D("0")}};

    // Fill on ZEC before ZEC has any mark is excluded from every horizon,
    // including "end".
    types::Fill early = FillOf(Side::kBuy, "1", "99", 5);
    early.fill_id = "early";
    b.NoteFill(early);

    b.Observe(At(10), kBtc, D("50000"), bal);
    b.Observe(At(10), kZec, D("100"), bal);

    // BTC ticks every second for 30 minutes while ZEC stays completely quiet.
    for (int t = 11; t <= 1810; ++t) {
        b.Observe(At(t), kBtc, D("50000"), bal);
    }
    // 5m = 300s: BTC keeps 301 marks (cutoff anchor + 300s window) and ZEC
    // keeps its 1 resting anchor mark from t=10.
    EXPECT_LE(b.RetainedMarks(), 305u);

    // Now ZEC fills at t=1810 against its 30-minute-old resting mark (100).
    types::Fill rested = FillOf(Side::kBuy, "1", "99", 1810);
    rested.fill_id = "rested";
    b.NoteFill(rested);
    b.Observe(At(1810), kZec, D("103"), bal);
    b.Observe(At(2200), kZec, D("105"), bal);

    auto s = b.Finish(At(2200), {early, rested});
    ASSERT_OK(s);
    ASSERT_EQ(s->markouts.size(), 6u);
    EXPECT_EQ(s->markouts[0].fills, 1u);
    EXPECT_EQ(s->markouts[0].pnl, D("1"));  // 100 - 99
    EXPECT_EQ(s->markouts[1].pnl, D("4"));  // 103 - 99
    EXPECT_EQ(s->markouts[4].pnl, D("4"));  // 103 - 99 at 5m (1810+300=2110)
    EXPECT_EQ(s->markouts[5].fills, 1u);    // `early` excluded from "end" too
    EXPECT_EQ(s->markouts[5].pnl, D("6"));  // 105 - 99 at end
}

TEST(BacktestSummaryTest,
     BoundsHistoryOver100kMarksWithBitForBitReferenceParity) {
    constexpr int kTotalMarks = 100'000;
    auto created = SummaryBuilder::Create(
        {kZec}, "USD", {{"USDT", D("10000")}}, At(0),
        std::chrono::milliseconds(0));
    ASSERT_OK(created);
    auto& b = *created;
    const std::vector<types::Balance> bal = {
        {"USDT", D("10000"), D("10000"), D("0")}};

    using Entry = std::pair<types::Timestamp, types::Decimal>;
    std::vector<Entry> full_history;
    full_history.reserve(kTotalMarks);
    std::vector<types::Fill> all_fills;

    // Deterministic timestamps (mostly 1s steps, with periodic same-timestamp
    // bursts and multi-minute gaps) and prices.
    std::int64_t ms = 10'000;
    std::size_t max_retained = 0;
    for (int i = 0; i < kTotalMarks; ++i) {
        if (i % 97 == 0) {
            // Same millisecond as previous mark.
        } else if (i % 4'000 == 1'999) {
            ms += 420'000;  // 7-minute quiet gap (> 5m horizon)
        } else {
            ms += 1'000;
        }
        const types::Timestamp t = types::FromEpochMillis(ms);
        const types::Decimal price =
            types::Decimal(10'000 + ((i * 37) % 500) - 250, 2);

        if (i % 500 == 3) {
            types::Fill f;
            f.fill_id = "f-" + std::to_string(all_fills.size());
            f.symbol = kZec;
            f.side = (all_fills.size() % 2 == 0) ? Side::kBuy : Side::kSell;
            f.quantity = types::Decimal(10 + (i % 7), 1);
            f.price = price + (f.side == Side::kBuy ? D("0.05") : D("-0.05"));
            f.fee = D("0.01");
            f.fee_asset = "USDT";
            f.time = t;
            b.NoteFill(f);
            all_fills.push_back(std::move(f));
        }

        b.Observe(t, kZec, price, bal);
        full_history.emplace_back(
            t, price.Rescale(8, types::Rounding::kNearest));
        max_retained = std::max(max_retained, b.RetainedMarks());
    }

    // 5m = 300s at ~1 mark/s plus bursts stays near ~310 marks, well under 1%
    // of the 100,000 marks replayed.
    EXPECT_LT(max_retained, 400u);

    const types::Timestamp end = types::FromEpochMillis(ms + 5'000);
    auto summary = b.Finish(end, all_fills);
    ASSERT_OK(summary);

    // Unpruned reference calculation matching the original Markouts() loop.
    const auto ref_mark_at = [&](types::Timestamp t,
                                 bool before) -> std::optional<types::Decimal> {
        const auto it = before ? std::ranges::lower_bound(full_history, t, {},
                                                          &Entry::first)
                               : std::ranges::upper_bound(full_history, t, {},
                                                          &Entry::first);
        if (it == full_history.begin()) {
            return std::nullopt;
        }
        return std::prev(it)->second;
    };
    std::vector<backtest::Markout> want(
        std::size(SummaryBuilder::kMarkoutHorizons) + 2);
    want.front().horizon = std::chrono::milliseconds(0);
    for (std::size_t i = 0; i < std::size(SummaryBuilder::kMarkoutHorizons);
         ++i) {
        want[i + 1].horizon = SummaryBuilder::kMarkoutHorizons[i];
    }
    for (const types::Fill& fill : all_fills) {
        if (!ref_mark_at(fill.time, true)) {
            continue;
        }
        const types::Decimal notional =
            (fill.price * fill.quantity).Rescale(8, types::Rounding::kNearest);
        for (backtest::Markout& m : want) {
            std::optional<types::Decimal> mid;
            if (!m.horizon) {
                mid = ref_mark_at(end, false);
            } else if (m.horizon->count() == 0) {
                mid = ref_mark_at(fill.time, true);
            } else if (fill.time + *m.horizon <= end) {
                mid = ref_mark_at(fill.time + *m.horizon, false);
            }
            if (!mid) {
                continue;
            }
            const types::Decimal edge = fill.side == Side::kBuy
                                            ? *mid - fill.price
                                            : fill.price - *mid;
            ++m.fills;
            m.pnl +=
                (edge * fill.quantity).Rescale(8, types::Rounding::kNearest);
            m.volume += notional;
        }
    }
    for (backtest::Markout& m : want) {
        m.bps = m.volume.Sign() > 0
                    ? types::Decimal::Divide(
                          m.pnl * types::Decimal::FromInt(10000), m.volume, 8,
                          types::Rounding::kNearest)
                          .Rescale(2, types::Rounding::kNearest)
                    : types::Decimal();
    }

    ASSERT_EQ(summary->markouts.size(), want.size());
    for (std::size_t i = 0; i < want.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(summary->markouts[i].horizon, want[i].horizon);
        EXPECT_EQ(summary->markouts[i].fills, want[i].fills);
        EXPECT_EQ(summary->markouts[i].pnl, want[i].pnl);
        EXPECT_EQ(summary->markouts[i].volume, want[i].volume);
        EXPECT_EQ(summary->markouts[i].bps, want[i].bps);
    }
}

TEST(BacktestSummaryTest, SimultaneousMarksValueTheBalancesTogether) {
    auto b = SummaryBuilder::Create({kBtc, kZec}, "USD",
                                    {{"USDT", D("30000")}}, At(0),
                                    std::chrono::minutes(1));
    ASSERT_OK(b);
    const std::pair<types::Symbol, types::Decimal> start[] = {
        {kBtc, D("50000")}, {kZec, D("3000")}};
    b->Observe(At(10), start, {{"USDT", D("30000"), D("30000"), D("0")}});

    // ZEC halved to 1500 and 16 ZEC were bought at 1500 (24,000 USDT spent):
    // equity stayed 30,000 throughout, whereas updating BTC's mark alone
    // first would value the 16 ZEC at the old 3000 (54,000 -> 30,000).
    const std::pair<types::Symbol, types::Decimal> after[] = {
        {kBtc, D("50000")}, {kZec, D("1500")}};
    b->Observe(At(20), after,
               {{"USDT", D("6000"), D("6000"), D("0")},
                {"ZEC", D("16"), D("16"), D("0")}});
    auto s = b->Finish(At(30), {});
    ASSERT_OK(s);
    EXPECT_EQ(s->start_equity, D("30000"));
    EXPECT_EQ(s->end_equity, D("30000"));
    EXPECT_EQ(s->max_drawdown, D("0"));
}

TEST(BacktestSummaryTest, MarksAtTheMidOrTheLastTrade) {
    types::Quote q;
    q.bid = D("99");
    q.ask = D("100");
    q.last = D("98");
    EXPECT_EQ(SummaryBuilder::MarkOf(q), D("99.5"));
    q.ask.reset();
    EXPECT_EQ(SummaryBuilder::MarkOf(q), D("98"));
    q.last.reset();
    EXPECT_FALSE(SummaryBuilder::MarkOf(q));
}

}  // namespace
