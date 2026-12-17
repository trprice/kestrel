#include "kestrel/strategy/trade_side.hpp"

#include <gtest/gtest.h>

#include <vector>

#include "test_helpers.hpp"

namespace kestrel::strategy {
namespace {

using kestrel::testing::D;
using types::Side;

types::Bar Bar(const char* open, const char* high, const char* low,
               const char* close) {
    types::Bar bar;
    bar.open = D(open);
    bar.high = D(high);
    bar.low = D(low);
    bar.close = D(close);
    bar.volume = D("7");
    return bar;
}

TEST(TradeSide, LongChangesNothing) {
    const TradeSide side;
    EXPECT_FALSE(side.Short());
    EXPECT_STREQ(side.Name(), "long");
    EXPECT_EQ(side.Price(D("101.5")), D("101.5"));
    EXPECT_EQ(side.OrderSide(Side::kBuy), Side::kBuy);
    const types::Bar bar = Bar("10", "12", "9", "11");
    EXPECT_EQ(side.Mirror(bar).high, D("12"));
    const std::vector<types::Bar> bars = {bar};
    EXPECT_EQ(side.Mirror(std::span<const types::Bar>(bars)).data(),
              bars.data());  // the same bars, not a copy
}

TEST(TradeSide, ShortNegatesPricesAndSwapsHighAndLow) {
    const TradeSide side(true);
    EXPECT_STREQ(side.Name(), "short");
    EXPECT_EQ(side.Price(D("101.5")), D("-101.5"));
    EXPECT_FALSE(side.Price(std::optional<types::Decimal>()));
    EXPECT_EQ(side.OrderSide(Side::kBuy), Side::kSell);
    EXPECT_EQ(side.OrderSide(Side::kSell), Side::kBuy);
    const types::Bar m = side.Mirror(Bar("10", "12", "9", "11"));
    EXPECT_EQ(m.open, D("-10"));
    EXPECT_EQ(m.high, D("-9"));  // the low is the short's best price
    EXPECT_EQ(m.low, D("-12"));
    EXPECT_EQ(m.close, D("-11"));
    EXPECT_EQ(m.volume, D("7"));  // not a price
    const std::vector<types::Bar> bars = {Bar("10", "12", "9", "11"),
                                          Bar("11", "13", "10", "12")};
    const auto mirrored = side.Mirror(std::span<const types::Bar>(bars));
    ASSERT_EQ(mirrored.size(), 2U);
    EXPECT_EQ(mirrored[1].low, D("-13"));
}

TEST(TradeSide, OrdersFillsAndUpdatesRoundTrip) {
    const TradeSide side(true);
    types::OrderRequest stop;
    stop.side = Side::kSell;  // a long's protective sell-stop
    stop.type = types::OrderType::kStop;
    stop.quantity = D("10");
    stop.stop_price = D("-105");
    const auto venue = side.Mirror(stop);
    EXPECT_EQ(venue.side, Side::kBuy);  // a short's buy-stop above
    EXPECT_EQ(venue.stop_price, D("105"));
    EXPECT_FALSE(venue.limit_price);
    EXPECT_EQ(venue.quantity, D("10"));  // never negated
    EXPECT_EQ(side.Mirror(venue).stop_price, stop.stop_price);

    types::OcoRequest pair;
    pair.side = Side::kSell;
    pair.limit_price = D("-90");
    pair.stop_price = D("-105");
    const auto oco = side.Mirror(pair);
    EXPECT_EQ(oco.side, Side::kBuy);
    EXPECT_EQ(oco.limit_price, D("90"));
    EXPECT_EQ(oco.stop_price, D("105"));

    types::Fill fill;
    fill.side = Side::kSell;  // the short's entry at the venue
    fill.price = D("100");
    fill.quantity = D("10");
    fill.fee = D("0.5");
    const auto trade = side.Mirror(fill);
    EXPECT_EQ(trade.side, Side::kBuy);  // a buy in the trade's terms
    EXPECT_EQ(trade.price, D("-100"));
    EXPECT_EQ(trade.quantity, D("10"));
    EXPECT_EQ(trade.fee, D("0.5"));

    types::OrderStatus status;
    status.side = Side::kBuy;
    status.stop_price = D("105");
    status.average_fill_price = D("105.25");
    const auto update = side.Mirror(status);
    EXPECT_EQ(update.side, Side::kSell);
    EXPECT_EQ(update.stop_price, D("-105"));
    EXPECT_EQ(update.average_fill_price, D("-105.25"));
    EXPECT_FALSE(update.limit_price);
}

}  // namespace
}  // namespace kestrel::strategy
