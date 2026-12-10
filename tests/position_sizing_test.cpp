#include "kestrel/strategy/position_sizing.hpp"

#include <chrono>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using kestrel::testing::RecordingVenue;
using strategy::ActiveBarSegment;
using strategy::AnnualizedVolatility;
using strategy::kMaxCapitalNotionalShare;
using strategy::PeriodsPerYear;
using strategy::QuoteBudget;
using strategy::SizePositionForNotional;
using strategy::VolatilitySizer;
using strategy::VolatilitySizingParams;
using strategy::VolatilityTargetWeight;
using types::Decimal;
using types::Side;
using types::Timeframe;

class SizingContext : public strategy::Context {
   public:
    types::Timestamp Now() const override { return now; }
    trading::TradingVenue& Venue() override { return venue; }
    types::Result<types::SymbolInfo> SymbolInfo(
        const types::Symbol& symbol) override {
        if (fail_symbol_info) {
            return types::MakeError(types::ErrorCategory::kNotFound,
                                    "no symbol info");
        }
        types::SymbolInfo out = info;
        out.symbol = symbol;
        return out;
    }
    std::span<const types::Bar> Bars(const types::Symbol&,
                                     Timeframe) const override {
        return bars;
    }

    types::Timestamp now = types::FromEpochSeconds(0);
    RecordingVenue venue;
    std::vector<types::Bar> bars;
    bool fail_symbol_info = false;
    types::SymbolInfo info{"BTC/USD", D("0.01"), D("0.001"), D("0.001"),
                           D("10")};
};

types::Bar MakeBar(std::int64_t epoch_seconds, const char* close) {
    types::Bar bar;
    bar.open_time = types::FromEpochSeconds(epoch_seconds);
    bar.open = bar.high = bar.low = bar.close = D(close);
    bar.volume = D("100");
    return bar;
}

TEST(PositionSizingTest, PeriodsPerYearValidatesTimeframeAndTradingDays) {
    EXPECT_EQ(PeriodsPerYear(Timeframe::kD1, 365), 365u);
    EXPECT_EQ(PeriodsPerYear(Timeframe::kD1, 252), 252u);
    EXPECT_EQ(PeriodsPerYear(Timeframe::kD1, 1), 1u);
    EXPECT_EQ(PeriodsPerYear(Timeframe::kD1, 366), 366u);
    EXPECT_EQ(PeriodsPerYear(Timeframe::kH1, 365), 8760u);
    EXPECT_EQ(PeriodsPerYear(Timeframe::kM15, 365), 35040u);
    EXPECT_EQ(PeriodsPerYear(Timeframe::kW1, 365), 52u);

    EXPECT_THROW(PeriodsPerYear(Timeframe::kD1, 0), std::invalid_argument);
    EXPECT_THROW(PeriodsPerYear(Timeframe::kD1, 367), std::invalid_argument);
    EXPECT_THROW(PeriodsPerYear(Timeframe::kH1, 252), std::invalid_argument);
    EXPECT_THROW(PeriodsPerYear(Timeframe::kMo1, 365), std::invalid_argument);
}

TEST(PositionSizingTest, ActiveBarSegmentStopsAtHaltOrRelistingGaps) {
    constexpr std::int64_t kDay = 86400;
    std::vector<types::Bar> bars = {
        MakeBar(0 * kDay, "100"),
        MakeBar(1 * kDay, "110"),
        MakeBar(2 * kDay, "90"),
        // 6-day weekend/holiday gap (<= 7 days): still one contiguous segment.
        MakeBar(8 * kDay, "100"),
        MakeBar(9 * kDay, "105"),
    };
    EXPECT_EQ(ActiveBarSegment(bars, Timeframe::kD1).size(), 5u);

    // 30-day delisting gap (> max(7 bars, 7 days)): segment starts after it.
    bars.push_back(MakeBar(40 * kDay, "500"));
    bars.push_back(MakeBar(41 * kDay, "505"));
    const auto after_gap = ActiveBarSegment(bars, Timeframe::kD1);
    ASSERT_EQ(after_gap.size(), 2u);
    EXPECT_EQ(after_gap.front().close, D("500"));
    // Need vol_bars + 1 bars after the gap; 2 bars is too short for vol_bars=2.
    EXPECT_FALSE(
        AnnualizedVolatility(bars, Timeframe::kD1, 2, 365).has_value());

    bars.push_back(MakeBar(42 * kDay, "499.95"));
    const auto vol = AnnualizedVolatility(bars, Timeframe::kD1, 2, 1);
    ASSERT_TRUE(vol.has_value());
    // Returns +1% and -1%: sample std dev = sqrt(((0.01)^2 + (-0.01)^2) / 1)
    // = 0.01 * sqrt(2) = 0.01414214.
    EXPECT_EQ(*vol, D("0.01414214"));
}

TEST(PositionSizingTest, VolatilityTargetWeightClampsAndNeverOverflows) {
    EXPECT_EQ(VolatilityTargetWeight(D("0"), D("0.5")), D("0"));
    EXPECT_EQ(VolatilityTargetWeight(D("-0.2"), D("0.5")), D("0"));
    EXPECT_EQ(VolatilityTargetWeight(D("0.2"), D("-0.5")), D("0"));
    EXPECT_EQ(VolatilityTargetWeight(D("0.2"), D("0.5"), D("0")), D("0"));

    // 0.20 / 0.50 = 0.40 (< 0.99 cap).
    EXPECT_EQ(VolatilityTargetWeight(D("0.20"), D("0.50")), D("0.4"));
    // 0.50 / 0.20 = 2.50 -> clamped at 0.99.
    EXPECT_EQ(VolatilityTargetWeight(D("0.50"), D("0.20")),
              kMaxCapitalNotionalShare);
    // Flat closes (volatility == 0) clamp to max_weight without dividing by 0.
    EXPECT_EQ(VolatilityTargetWeight(D("0.25"), D("0")),
              kMaxCapitalNotionalShare);
    // Huge target / tiny volatility clamps without Decimal overflow, even with
    // a custom max_weight above 10^11.
    EXPECT_EQ(VolatilityTargetWeight(D("1000000000"), Decimal(1, 18)),
              kMaxCapitalNotionalShare);
    const Decimal huge_cap = *Decimal::Parse("1000000000000000");
    EXPECT_EQ(VolatilityTargetWeight(D("1000000"), Decimal(1, 10), huge_cap),
              huge_cap);
}

TEST(PositionSizingTest, SizePositionForNotionalRoundsCapsAndHandlesExtremes) {
    const types::SymbolInfo info{"BTC/USD", D("0.01"), D("0.001"), D("0.01"),
                                 D("10")};
    // 500 / 100 = 5.
    EXPECT_EQ(SizePositionForNotional(D("500"), D("100"), info), D("5"));
    // Short / mirrored negative entry price uses |entry_price|.
    EXPECT_EQ(SizePositionForNotional(D("500"), D("-100"), info), D("5"));
    // Rounds down to lot_size (100 / 30 = 3.3333... -> 3.333).
    EXPECT_EQ(SizePositionForNotional(D("100"), D("30"), info), D("3.333"));
    // Capped by max_quantity, and off-lot max_quantity rounds down to lot_size.
    EXPECT_EQ(SizePositionForNotional(D("500"), D("100"), info, D("2.5009")),
              D("2.5"));
    // Below min_order_size (0.009 < 0.01) or min_notional (5 < 10).
    EXPECT_FALSE(SizePositionForNotional(D("0.9"), D("100"), info).has_value());
    EXPECT_FALSE(SizePositionForNotional(D("5"), D("100"), info).has_value());
    EXPECT_FALSE(SizePositionForNotional(D("0"), D("100"), info).has_value());
    EXPECT_FALSE(SizePositionForNotional(D("100"), D("0"), info).has_value());

    // Overflow-safe: uncapped quotient exceeding int64 returns nullopt cleanly;
    // with a representable max_quantity cap, returns the cap without throwing.
    const types::SymbolInfo no_min_notional{"MEME/USD", D("0.0000000001"),
                                            D("0.001"), D("0.01"), D("0")};
    const Decimal huge_notional = *Decimal::Parse("9000000000000000000");
    const Decimal tiny_price(1, 10);
    EXPECT_FALSE(SizePositionForNotional(huge_notional, tiny_price,
                                         no_min_notional)
                     .has_value());
    EXPECT_EQ(SizePositionForNotional(huge_notional, tiny_price,
                                      no_min_notional, D("42")),
              D("42"));
    // Huge max_quantity cap does not overflow min_notional product check.
    EXPECT_EQ(SizePositionForNotional(D("500"), D("100"), info,
                                      *Decimal::Parse("1000000000000000")),
              D("5"));
    // Unnormalized lot_size ("1.00000000", scale 8 as on Binance.US) does not
    // overflow RoundToIncrement on large whole-unit sizes (5e11).
    const types::SymbolInfo unnorm_lot{"SHIB/USD", Decimal(1, 8),
                                       Decimal(100000000, 8), D("1"), D("1")};
    EXPECT_EQ(SizePositionForNotional(D("500000"), Decimal(1, 6), unnorm_lot),
              D("500000000000"));
    // Huge max_quantity active cap that cannot fit in lot_size's scale (1e16 at
    // scale 3 > INT64_MAX) returns nullopt cleanly without throwing.
    EXPECT_FALSE(SizePositionForNotional(
                     huge_notional, tiny_price, no_min_notional,
                     *Decimal::Parse("10000000000000000"))
                     .has_value());
    // lot_size == 0 falls back to coarser scales rather than failing at scale 8
    // when notional / price fits in scale <= 7.
    const types::SymbolInfo zero_lot{"RAW/USD", D("0.01"), D("0"), D("1"),
                                     D("0")};
    EXPECT_EQ(SizePositionForNotional(D("500000"), Decimal(1, 6), zero_lot),
              D("500000000000"));
}

TEST(PositionSizingTest,
     QuoteBudgetTracksLossesCapsProfitsAdoptedAndCountedSells) {
    EXPECT_THROW(QuoteBudget("USD", D("-1")), std::invalid_argument);

    SizingContext ctx;
    const strategy::LogContext log;
    ctx.venue.balances = {{"USD", D("10000"), D("10000"), D("0")}};

    // Unallocated uses full available balance.
    QuoteBudget unallocated("USD", D("0"));
    EXPECT_EQ(unallocated.AvailableCapital(ctx, log), D("10000"));

    // Allocated to 1,000 on a 10,000 account:
    QuoteBudget budget("USD", D("1000"));
    EXPECT_EQ(budget.AvailableCapital(ctx, log), D("1000"));

    // Losing round trip: buy 5 @ 100 + 1 USD fee (501), sell 5 @ 90 + 1 USD fee
    // (-449) -> net quote spent = +52 -> remaining allocation = 948.
    budget.NoteBuy(D("5"), D("100"), D("1"));
    budget.NoteSell(D("5"), D("90"), D("1"));
    EXPECT_EQ(budget.NetQuoteSpent(), D("52"));
    EXPECT_EQ(budget.AvailableCapital(ctx, log), D("948"));

    // Winning trade (+200 profit -> net spent = -148): allocation stays capped
    // at 1,000 rather than compounding past the cap.
    budget.NoteBuy(D("5"), D("100"));
    budget.NoteSell(D("5"), D("140"));
    EXPECT_EQ(budget.NetQuoteSpent(), D("-148"));
    EXPECT_EQ(budget.AvailableCapital(ctx, log), D("1000"));

    // Account free cash below remaining allocation still clamps to available.
    ctx.venue.balances = {{"USD", D("10000"), D("400"), D("9600")}};
    EXPECT_EQ(budget.AvailableCapital(ctx, log), D("400"));
    ctx.venue.balances = {{"USD", D("10000"), D("10000"), D("0")}};

    // Adopted unpriced holding locked at reference_price, then overdue stop
    // settled via NoteCountedSell and later reconciled by actual fill.
    budget.Reset();
    budget.NoteAdopted(D("4"), D("0"));  // unpriced until first reference price
    EXPECT_FALSE(budget.AvailableCapital(ctx, log).has_value());
    // At reference price 200, 4 * 200 = 800 is deployed -> 200 remaining.
    EXPECT_EQ(budget.AvailableCapital(ctx, log, D("200")), D("200"));
    // Overdue stop "stop-1" settles 4 shares at estimated 180 (-720 -> net +80
    // loss -> 920 remaining).
    budget.NoteCountedSell("stop-1", D("4"), D("180"));
    EXPECT_EQ(budget.AvailableCapital(ctx, log, D("180")), D("920"));
    // Late fill arrives at actual 175 with 2 USD fee (-700 + 2 = -698 -> net
    // +102 loss -> 898 remaining, exact with zero estimate drift).
    budget.ReconcileCountedSell("stop-1", D("4"), D("175"), D("2"));
    EXPECT_EQ(budget.NetQuoteSpent(), D("102"));
    EXPECT_EQ(budget.AvailableCapital(ctx, log), D("898"));

    // ReconcileCountedSell ignores empty/unknown order_ids and non-positive
    // actual_price without losing or double-crediting the sale.
    budget.ReconcileCountedSell("", D("4"), D("175"));
    budget.ReconcileCountedSell("stop-1", D("4"), D("175"));  // already erased
    EXPECT_EQ(budget.NetQuoteSpent(), D("102"));
    budget.NoteCountedSell("stop-2", D("1"), D("150"));
    budget.ReconcileCountedSell("stop-2", D("1"), D("0"));  // keeps estimate
    EXPECT_EQ(budget.AvailableCapital(ctx, log, D("-150")), D("1000"));
    budget.ReconcileCountedSell("stop-2", D("1"), D("102"));
    EXPECT_EQ(budget.NetQuoteSpent(), D("0"));

    // NoteFill counts quote-asset fees and ignores base-asset fees.
    types::Fill f_buy;
    f_buy.side = Side::kBuy;
    f_buy.quantity = D("1");
    f_buy.price = D("100");
    f_buy.fee = D("0.01");
    f_buy.fee_asset = "BTC";
    budget.NoteFill(f_buy);
    EXPECT_EQ(budget.NetQuoteSpent(), D("100"));
    types::Fill f_sell = f_buy;
    f_sell.side = Side::kSell;
    f_sell.fee = D("1.5");
    f_sell.fee_asset = "USD";
    budget.NoteFill(f_sell);
    EXPECT_EQ(budget.NetQuoteSpent(), D("1.5"));

    // Exhausted allocation and failed balance reads return nullopt.
    budget.NoteBuy(D("10"), D("100"));
    EXPECT_FALSE(budget.AvailableCapital(ctx, log).has_value());
    ctx.venue.fail_balances = true;
    EXPECT_FALSE(unallocated.AvailableCapital(ctx, log).has_value());
}

TEST(PositionSizingTest, VolatilitySizerValidatesAndSizesEndToEnd) {
    // Disabled sizer requires positive quantity and rejects stray allocation.
    EXPECT_THROW(
        VolatilitySizer("BTC/USD", Timeframe::kH1, D("0"), {}),
        std::invalid_argument);
    VolatilitySizingParams alloc_only;
    alloc_only.allocation = D("500");
    EXPECT_THROW(
        VolatilitySizer("BTC/USD", Timeframe::kH1, D("1"), alloc_only),
        std::invalid_argument);
    EXPECT_NO_THROW(VolatilitySizer("BTC/USD", Timeframe::kMo1, D("1"), {}));

    // Enabled sizer allows quantity == 0 (uncapped), rejects negative quantity,
    // calendar timeframes, missing quote asset, and bad vol_bars/days_per_year.
    VolatilitySizingParams on;
    on.target_vol = D("0.01414214");  // matches 1% per-bar std dev at 1 bar/yr
    on.vol_bars = 2;
    on.days_per_year = 1;
    EXPECT_NO_THROW(VolatilitySizer("BTC/USD", Timeframe::kD1, D("0"), on));
    EXPECT_THROW(VolatilitySizer("BTC/USD", Timeframe::kD1, D("-1"), on),
                 std::invalid_argument);
    EXPECT_THROW(VolatilitySizer("BTC/USD", Timeframe::kMo1, D("0"), on),
                 std::invalid_argument);
    VolatilitySizingParams no_quote = on;
    no_quote.default_quote_asset.clear();
    EXPECT_THROW(VolatilitySizer("SPY", Timeframe::kD1, D("0"), no_quote),
                 std::invalid_argument);
    // Pair symbol carries its own quote asset even when default_quote_asset=""
    // or spelt in unnormalized form ("btc-usdt").
    EXPECT_NO_THROW(
        VolatilitySizer("BTC/USDT", Timeframe::kD1, D("0"), no_quote));
    VolatilitySizer unnorm_sym("btc-usdt", Timeframe::kD1, D("0"), no_quote);
    EXPECT_EQ(unnorm_sym.QuoteAsset(), "USDT");

    VolatilitySizingParams half_target = on;
    half_target.target_vol = D("0.00707107");  // half of 0.01414214 -> w = 0.5
    VolatilitySizer sizer("BTC/USD", Timeframe::kD1, D("0"), half_target);
    EXPECT_TRUE(sizer.Enabled());
    EXPECT_EQ(sizer.WarmupBars(), 3u);

    SizingContext ctx;
    const strategy::LogContext log;
    ctx.venue.balances = {{"USD", D("10000"), D("10000"), D("0")}};
    constexpr std::int64_t kDay = 86400;
    ctx.bars = {MakeBar(0, "100"), MakeBar(kDay, "101")};
    // Only 2 bars (< vol_bars + 1 = 3): returns nullopt.
    EXPECT_FALSE(
        sizer.EntryQuantity(ctx, ctx.bars, D("100"), D("0"), log).has_value());

    // 3rd bar gives returns +1% and -1% -> vol = 0.01414214 -> weight = 0.5 ->
    // notional = 5,000 USD -> 5,000 / 99.99 = 50.005 units (lot 0.001).
    ctx.bars.push_back(MakeBar(2 * kDay, "99.99"));
    EXPECT_EQ(sizer.EntryQuantity(ctx, ctx.bars, D("99.99"), D("0"), log),
              D("50.005"));
    // With max_quantity = 12.5, caps at 12.5.
    EXPECT_EQ(sizer.EntryQuantity(ctx, ctx.bars, D("99.99"), D("12.5"), log),
              D("12.5"));
    // SymbolInfo failure refuses safely rather than sending unrounded units.
    ctx.fail_symbol_info = true;
    EXPECT_FALSE(sizer.EntryQuantity(ctx, ctx.bars, D("99.99"), D("0"), log)
                     .has_value());
}

}  // namespace
