#include "kestrel/strategy/spot_book.hpp"

#include <gtest/gtest.h>

#include <map>
#include <span>
#include <string>
#include <vector>

#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace kestrel::strategy {
namespace {

using kestrel::testing::D;
using types::Side;
using types::Timeframe;

types::Timestamp Day(int d) {
    return types::FromEpochSeconds(std::int64_t{d} * 86400);
}

// Each period is complete once every symbol's bar is in, or late, once a
// bar of the next arrives; bars of a period already complete are ignored.
// A symbol that missed a period is not waited for again until it sends a
// bar, so a halted symbol holds up only the first period it misses.
TEST(PeriodGate, CompletesAPeriodOnceEverySymbolsBarIsIn) {
    PeriodGate gate(2);
    EXPECT_TRUE(gate.Add("A/USD", Day(1)).empty());
    EXPECT_EQ(gate.Add("B/USD", Day(1)), std::vector{Day(1)});
    EXPECT_TRUE(gate.Add("B/USD", Day(1)).empty());  // again: ignored
    EXPECT_TRUE(gate.Add("A/USD", Day(0)).empty());  // older: ignored
    // B's bar for day 2 never comes: day 2 completes on A's bar of day 3,
    // and day 3 with it, as B is no longer waited for.
    EXPECT_TRUE(gate.Add("A/USD", Day(2)).empty());
    EXPECT_EQ(gate.Add("A/USD", Day(3)), (std::vector{Day(2), Day(3)}));
    EXPECT_TRUE(gate.Add("B/USD", Day(2)).empty());  // too late
    // B is back on day 3, after it completed: waited for from day 4.
    EXPECT_TRUE(gate.Add("B/USD", Day(3)).empty());
    EXPECT_TRUE(gate.Add("A/USD", Day(4)).empty());
    EXPECT_EQ(gate.Add("B/USD", Day(4)), std::vector{Day(4)});
    // Halted for good: only its first missing day is late.
    EXPECT_TRUE(gate.Add("A/USD", Day(5)).empty());
    EXPECT_EQ(gate.Add("A/USD", Day(6)), (std::vector{Day(5), Day(6)}));
    EXPECT_EQ(gate.Add("A/USD", Day(7)), std::vector{Day(7)});
    PeriodGate one(1);
    EXPECT_EQ(one.Add("A/USD", Day(5)), std::vector{Day(5)});
    EXPECT_EQ(one.Add("A/USD", Day(6)), std::vector{Day(6)});
}

class BookContext : public Context {
   public:
    types::Timestamp Now() const override { return Day(1); }
    trading::TradingVenue& Venue() override { return venue; }
    types::Result<types::SymbolInfo> SymbolInfo(
        const types::Symbol& symbol) override {
        return types::SymbolInfo{symbol, D("0.01"), D("0.1"), D("0.1"), D("5")};
    }
    std::span<const types::Bar> Bars(const types::Symbol& symbol,
                                     Timeframe) const override {
        const auto it = bars.find(symbol);
        return it == bars.end() ? std::span<const types::Bar>()
                                : std::span<const types::Bar>(it->second);
    }
    void Price(const types::Symbol& symbol, const char* close) {
        types::Bar bar;
        bar.open_time = Day(1);
        bar.open = bar.high = bar.low = bar.close = D(close);
        bars[symbol] = {bar};
    }
    // What the runner reports for the book's own buys; unset: like a context
    // that tracks no orders.
    types::Result<types::Decimal> OwnBuyReserve(
        const std::string& quote_asset) override {
        if (own_reserve) {
            return *own_reserve;
        }
        return Context::OwnBuyReserve(quote_asset);
    }
    types::Decimal VenueFilled(const types::Symbol&,
                               const std::string& order_id) override {
        const auto it = venue_filled.find(order_id);
        return it == venue_filled.end() ? types::Decimal() : it->second;
    }
    kestrel::testing::RecordingVenue venue;
    std::map<types::Symbol, std::vector<types::Bar>> bars;
    std::optional<types::Result<types::Decimal>> own_reserve;
    std::map<std::string, types::Decimal> venue_filled;
};

types::Fill FillOf(const char* id, Side side, const char* quantity,
                   const char* fee = "0", const char* fee_asset = "USD") {
    types::Fill fill;
    fill.order_id = id;
    fill.symbol = "A/USD";
    fill.side = side;
    fill.quantity = D(quantity);
    fill.price = D("10");
    fill.fee = D(fee);
    fill.fee_asset = fee_asset;
    return fill;
}

// Holdings count what was bought less a fee in the coin; what can be sold is
// that to the lot, and nothing under the minimum order or notional (5 USD).
TEST(SpotBook, CountsFillsAndSellsWhatIsLeft) {
    BookContext context;
    context.Price("A/USD", "10");
    context.venue.balances = {{"USD", D("100"), D("90"), D("10")}};
    SpotBook book({"A/USD", "B/USD"}, Timeframe::kD1);
    EXPECT_EQ(book.Quote(), "USD");
    book.OnFill(FillOf("o1", Side::kBuy, "2", "0.01", "A"));
    EXPECT_EQ(book.Held("A/USD"), D("1.99"));
    EXPECT_EQ(book.Sellable(context, "A/USD"), D("1.9"));
    EXPECT_EQ(*book.Equity(context), D("109.9"));  // 90 free + 1.99 x 10
    EXPECT_EQ(*book.FreeCash(context), D("90"));
    book.OnFill(FillOf("o2", Side::kSell, "1.6"));
    EXPECT_EQ(book.Held("A/USD"), D("0.39"));
    EXPECT_EQ(book.Sellable(context, "A/USD"), D("0"));  // 3.9 USD: dust
    EXPECT_THROW(SpotBook({"A/USD", "B/EUR"}, Timeframe::kD1),
                 std::invalid_argument);
    EXPECT_THROW(SpotBook({"A/USD", "A/USD"}, Timeframe::kD1),
                 std::invalid_argument);
    EXPECT_THROW(SpotBook({"A"}, Timeframe::kD1), std::invalid_argument);
    // Two symbols of one coin would share its balance (and AdoptHoldings
    // would take it over twice); with one quote asset, only an equity ticker
    // beside its own pair can do that.
    EXPECT_THROW(SpotBook({"SPY", "SPY/USD"}, Timeframe::kD1, "USD"),
                 std::invalid_argument);
}

// AdoptHoldings takes over the free part of each coin of the universe, and
// Adopted reports exactly that (for Strategy::AdoptedPositions), not what is
// bought later.
TEST(SpotBook, AdoptedIsWhatAdoptHoldingsTookOver) {
    BookContext context;
    context.venue.balances = {{"A", D("2"), D("1.5"), D("0.5")},
                              {"C", D("9"), D("9"), D("0")},
                              {"USD", D("100"), D("100"), D("0")}};
    SpotBook book({"A/USD", "B/USD"}, Timeframe::kD1);
    book.AdoptHoldings(context, false);
    EXPECT_TRUE(book.Adopted().empty());
    book.AdoptHoldings(context, true);
    EXPECT_EQ(book.Adopted(),
              (std::map<types::Symbol, types::Decimal>{{"A/USD", D("1.5")}}));
    book.OnFill(FillOf("o1", Side::kBuy, "1"));
    EXPECT_EQ(book.Held("A/USD"), D("2.5"));
    EXPECT_EQ(book.Adopted().at("A/USD"), D("1.5"));
}

// An order whose closing update never came is found closed by Reconcile,
// which counts its fill once: the fill arriving later is not counted again.
TEST(SpotBook, ReconcileCountsAnOrderFoundClosedOnce) {
    BookContext context;
    context.Price("A/USD", "10");
    SpotBook book({"A/USD"}, Timeframe::kD1);
    const auto id = book.Place(context, "A/USD", Side::kBuy, D("3"));
    ASSERT_TRUE(id);
    EXPECT_TRUE(book.OrdersOut());
    EXPECT_FALSE(book.SellOut());
    types::OrderStatus status;
    status.order_id = *id;
    status.symbol = "A/USD";
    status.state = types::OrderState::kFilled;
    status.filled_quantity = D("3");
    context.venue.order_states[*id] = status;
    const auto closed = book.Reconcile(context);
    ASSERT_EQ(closed.size(), 1u);
    EXPECT_FALSE(closed[0].sell);
    EXPECT_FALSE(book.OrdersOut());
    EXPECT_EQ(book.Held("A/USD"), D("3"));
    book.OnFill(FillOf(id->c_str(), Side::kBuy, "3"));
    EXPECT_EQ(book.Held("A/USD"), D("3"));
    // An update for an order no longer tracked is not ours.
    EXPECT_FALSE(book.OnOrderUpdate(status));
}

// A market order the venue reports filled at once (the paper venue and
// Binance.US do) is out until its fills total its quantity: its cash has
// moved, but the holdings count it only once the fills come.
TEST(SpotBook, AnOrderFilledAtOnceIsOutUntilItsFillsCome) {
    BookContext context;
    context.Price("A/USD", "10");
    context.venue.ack_state = types::OrderState::kFilled;
    SpotBook book({"A/USD"}, Timeframe::kD1);
    const auto buy = book.Place(context, "A/USD", Side::kBuy, D("3"));
    ASSERT_TRUE(buy);
    EXPECT_TRUE(book.OrdersOut());
    book.OnFill(FillOf(buy->c_str(), Side::kBuy, "1"));
    EXPECT_TRUE(book.OrdersOut());
    book.OnFill(FillOf(buy->c_str(), Side::kBuy, "2"));
    EXPECT_FALSE(book.OrdersOut());
    EXPECT_EQ(book.Held("A/USD"), D("3"));
    // Its closing update after the fills: already dropped.
    types::OrderStatus status;
    status.order_id = *buy;
    status.symbol = "A/USD";
    status.state = types::OrderState::kFilled;
    status.filled_quantity = D("3");
    EXPECT_FALSE(book.OnOrderUpdate(status));
    EXPECT_EQ(book.Held("A/USD"), D("3"));
    // Refused at once: not placed, and not out.
    context.venue.ack_state = types::OrderState::kRejected;
    EXPECT_FALSE(book.Place(context, "A/USD", Side::kBuy, D("1")));
    EXPECT_FALSE(book.OrdersOut());
}

// A closing update that comes before the order's fills counts what it says
// filled; the fills, when they come, are not counted again (a fee in the
// coin still is).
TEST(SpotBook, AnUpdateAheadOfTheFillsCountsThemOnce) {
    BookContext context;
    context.Price("A/USD", "10");
    SpotBook book({"A/USD"}, Timeframe::kD1);
    const auto id = book.Place(context, "A/USD", Side::kBuy, D("3"));
    ASSERT_TRUE(id);
    types::OrderStatus status;
    status.order_id = *id;
    status.symbol = "A/USD";
    status.state = types::OrderState::kFilled;
    status.filled_quantity = D("3");
    const auto done = book.OnOrderUpdate(status);
    ASSERT_TRUE(done);
    EXPECT_TRUE(done->filled);
    EXPECT_FALSE(done->sell);
    EXPECT_FALSE(book.OrdersOut());
    EXPECT_EQ(book.Held("A/USD"), D("3"));
    book.OnFill(FillOf(id->c_str(), Side::kBuy, "3", "0.01", "A"));
    EXPECT_EQ(book.Held("A/USD"), D("2.99"));
    // A sell cancelled part filled, its fill not seen: what filled is sold.
    const auto sell = book.Place(context, "A/USD", Side::kSell, D("2"));
    ASSERT_TRUE(sell);
    status.order_id = *sell;
    status.state = types::OrderState::kCancelled;
    status.filled_quantity = D("1.5");
    const auto cancelled = book.OnOrderUpdate(status);
    ASSERT_TRUE(cancelled);
    EXPECT_FALSE(cancelled->filled);
    EXPECT_TRUE(cancelled->sell);
    EXPECT_EQ(book.Held("A/USD"), D("1.49"));
    book.OnFill(FillOf(sell->c_str(), Side::kSell, "1.5"));
    EXPECT_EQ(book.Held("A/USD"), D("1.49"));
}

TEST(SpotBook,
     UnansweredOrdersStayOutAdoptUpdatesOrFillsAndClearOnGraceExpiry) {
    BookContext context;
    context.Price("A/USD", "10");
    context.Price("B/USD", "10");
    SpotBook book({"A/USD", "B/USD"}, Timeframe::kD1);

    // 1. Unanswered buy marks OrdersOut() and HasPending("A/USD").
    context.venue.reject_category = types::ErrorCategory::kTimeout;
    EXPECT_FALSE(book.Place(context, "A/USD", Side::kBuy, D("2")));
    EXPECT_TRUE(book.OrdersOut());
    EXPECT_EQ(book.OrderCount(), 1u);
    EXPECT_TRUE(book.HasPending("A/USD"));
    EXPECT_FALSE(book.SellOut());

    // Adopted active on OnOrderUpdate -> moves from pending to mOrders.
    types::OrderStatus active;
    active.order_id = "ord-a1";
    active.symbol = "A/USD";
    active.side = Side::kBuy;
    active.state = types::OrderState::kNew;
    active.quantity = D("2");
    EXPECT_FALSE(book.OnOrderUpdate(active));
    EXPECT_FALSE(book.HasPending("A/USD"));
    EXPECT_TRUE(book.OrdersOut());

    book.OnFill(FillOf("ord-a1", Side::kBuy, "2"));
    EXPECT_FALSE(book.OrdersOut());
    EXPECT_EQ(book.Held("A/USD"), D("2"));

    // 2. Unanswered sell sets SellOut(), then clears on grace-expiry kExpired
    // (empty order_id) without corrupting mCounted or Held().
    context.venue.reject_category = types::ErrorCategory::kNetwork;
    EXPECT_FALSE(book.Place(context, "A/USD", Side::kSell, D("2")));
    EXPECT_TRUE(book.OrdersOut());
    EXPECT_TRUE(book.SellOut());

    types::OrderStatus expired;
    expired.symbol = "A/USD";
    expired.side = Side::kSell;
    expired.state = types::OrderState::kExpired;
    const auto done = book.OnOrderUpdate(expired);
    ASSERT_TRUE(done);
    EXPECT_TRUE(done->sell);
    EXPECT_FALSE(done->filled);
    EXPECT_EQ(done->symbol, "A/USD");
    EXPECT_FALSE(book.OrdersOut());
    EXPECT_FALSE(book.SellOut());
    EXPECT_EQ(book.Held("A/USD"), D("2"));

    // Late fill arriving after grace expiry still updates holdings cleanly!
    book.OnFill(FillOf("late-sell", Side::kSell, "2"));
    EXPECT_EQ(book.Held("A/USD"), D("0"));
}

TEST(SpotBook, RejectsNegativeAllocationAndExposesConfiguredBudget) {
    EXPECT_THROW(SpotBook({"A/USD"}, Timeframe::kD1, {}, D("-0.01")),
                 std::invalid_argument);
    SpotBook uncapped({"A/USD"}, Timeframe::kD1);
    EXPECT_EQ(uncapped.Allocation(), D("0"));
    SpotBook budgeted({"A/USD"}, Timeframe::kD1, {}, D("500"));
    EXPECT_EQ(budgeted.Allocation(), D("500"));
}

TEST(SpotBook, AllocationCapsFreeCashAndEquityAndClampsWhenHoldingsRise) {
    BookContext context;
    context.Price("A/USD", "10");
    context.Price("B/USD", "20");
    context.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};

    SpotBook book({"A/USD", "B/USD"}, Timeframe::kD1, {}, D("400"));
    EXPECT_EQ(*book.FreeCash(context), D("400"));
    EXPECT_EQ(*book.Equity(context), D("400"));

    // Bought 15 A/USD at 10 (H = 150); account still holds 850 USD total.
    book.OnFill(FillOf("o1", Side::kBuy, "15"));
    context.venue.balances = {{"USD", D("850"), D("850"), D("0")}};
    EXPECT_EQ(*book.FreeCash(context), D("250"));  // 400 - 150
    EXPECT_EQ(*book.Equity(context), D("400"));    // 150 + 250

    // Holdings appreciate above allocation (15 x 30 = 450 > 400): FreeCash
    // clamps to 0 and Equity equals H (450), without dipping into the 850 USD.
    context.Price("A/USD", "30");
    EXPECT_EQ(*book.FreeCash(context), D("0"));
    EXPECT_EQ(*book.Equity(context), D("450"));

    // Available quote cash below remaining budget (A_eff = 120 < 400 - 150).
    context.Price("A/USD", "10");
    context.venue.balances = {{"USD", D("850"), D("120"), D("730")}};
    EXPECT_EQ(*book.FreeCash(context), D("120"));
    EXPECT_EQ(*book.Equity(context), D("270"));  // 150 + 120

    // Quote asset absent from balances -> A_eff = 0.
    context.venue.balances = {{"EUR", D("500"), D("500"), D("0")}};
    EXPECT_EQ(*book.FreeCash(context), D("0"));
    EXPECT_EQ(*book.Equity(context), D("150"));

    // Missing price for a held symbol fails closed for Equity and allocated
    // FreeCash, while uncapped FreeCash still reports A_eff.
    context.venue.balances = {{"USD", D("500"), D("500"), D("0")}};
    context.bars.erase("A/USD");
    EXPECT_FALSE(book.FreeCash(context).has_value());
    EXPECT_FALSE(book.Equity(context).has_value());
    SpotBook uncapped({"A/USD"}, Timeframe::kD1);
    uncapped.OnFill(FillOf("u1", Side::kBuy, "1"));
    EXPECT_EQ(*uncapped.FreeCash(context), D("500"));
    EXPECT_FALSE(uncapped.Equity(context).has_value());

    // GetBalances() failure fails closed everywhere.
    context.venue.fail_balances = true;
    EXPECT_FALSE(book.FreeCash(context).has_value());
    EXPECT_FALSE(book.Equity(context).has_value());
    EXPECT_FALSE(uncapped.FreeCash(context).has_value());
}

TEST(SpotBook, ExcludesSiblingLockedCashAndPreservesOwnOpenAndPendingBuys) {
    BookContext context;
    context.Price("A/USD", "10");
    context.Price("B/USD", "20");
    // Sibling slot locked 400 USD (total 1000, available 600); B_self == 0.
    context.venue.balances = {{"USD", D("1000"), D("600"), D("400")}};

    SpotBook uncapped({"A/USD", "B/USD"}, Timeframe::kD1);
    uncapped.OnFill(FillOf("s0", Side::kBuy, "5"));  // H = 50
    EXPECT_EQ(*uncapped.FreeCash(context), D("600"));
    EXPECT_EQ(*uncapped.Equity(context), D("650"));  // excludes sibling 400

    // Own open buy (mOrders): buy 15 A/USD at 10 -> B_self = 150.
    SpotBook budgeted({"A/USD", "B/USD"}, Timeframe::kD1, {}, D("400"));
    context.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};
    const auto buy_id = budgeted.Place(context, "A/USD", Side::kBuy, D("15"));
    ASSERT_TRUE(buy_id);
    // Venue locks 150 for this order (available = 850).
    context.venue.balances = {{"USD", D("1000"), D("850"), D("150")}};
    EXPECT_EQ(*budgeted.FreeCash(context), D("250"));  // 400 - 150
    EXPECT_EQ(*budgeted.Equity(context), D("400"));    // 0 + 150 + 250

    const auto u_buy = uncapped.Place(context, "A/USD", Side::kBuy, D("15"));
    ASSERT_TRUE(u_buy);
    context.venue.balances = {{"USD", D("1000"), D("450"), D("550")}};
    EXPECT_EQ(*uncapped.FreeCash(context), D("450"));
    EXPECT_EQ(*uncapped.Equity(context), D("650"));  // 50 + 150 + 450

    // Partial fill of 5 A/USD on budgeted: H = 50, B_self = 100, Equity = 400.
    budgeted.OnFill(FillOf(buy_id->c_str(), Side::kBuy, "5"));
    context.venue.balances = {{"USD", D("950"), D("850"), D("100")}};
    EXPECT_EQ(*budgeted.FreeCash(context), D("250"));
    EXPECT_EQ(*budgeted.Equity(context), D("400"));

    // Remaining 10 fill: H = 150, B_self = 0.
    budgeted.OnFill(FillOf(buy_id->c_str(), Side::kBuy, "10"));
    context.venue.balances = {{"USD", D("850"), D("850"), D("0")}};
    EXPECT_EQ(*budgeted.FreeCash(context), D("250"));
    EXPECT_EQ(*budgeted.Equity(context), D("400"));

    // Unanswered buy (mPending) of 10 B/USD at 20 -> B_self = 200.
    context.venue.reject_category = types::ErrorCategory::kTimeout;
    EXPECT_FALSE(budgeted.Place(context, "B/USD", Side::kBuy, D("10")));
    context.venue.reject_category.reset();
    EXPECT_EQ(*budgeted.FreeCash(context), D("50"));  // 400 - 150 - 200
    EXPECT_EQ(*budgeted.Equity(context), D("400"));   // 150 + 200 + 50

    // Fallback to placed_price when B/USD bars are absent, including after
    // Reconcile adopts the pending order via TrackOrder into mOrders.
    context.bars.erase("B/USD");
    EXPECT_EQ(*budgeted.FreeCash(context), D("50"));
    EXPECT_EQ(*budgeted.Equity(context), D("400"));

    types::OrderStatus adopted;
    adopted.order_id = "adopted-b1";
    adopted.symbol = "B/USD";
    adopted.side = Side::kBuy;
    adopted.type = types::OrderType::kMarket;
    adopted.quantity = D("10");
    adopted.state = types::OrderState::kNew;
    adopted.created_time = context.Now();
    context.venue.order_states["adopted-b1"] = adopted;
    EXPECT_TRUE(budgeted.Reconcile(context).empty());
    EXPECT_FALSE(budgeted.HasPending("B/USD"));
    EXPECT_TRUE(budgeted.OrdersOut());
    EXPECT_EQ(*budgeted.FreeCash(context), D("50"));
    EXPECT_EQ(*budgeted.Equity(context), D("400"));

    // Also preserves placed_price when OnOrderUpdate adopts a PendingOrder.
    SpotBook via_update({"B/USD"}, Timeframe::kD1, {}, D("300"));
    context.Price("B/USD", "20");
    context.venue.reject_category = types::ErrorCategory::kTimeout;
    EXPECT_FALSE(via_update.Place(context, "B/USD", Side::kBuy, D("5")));
    context.venue.reject_category.reset();
    context.bars.erase("B/USD");
    adopted.order_id = "adopted-b2";
    adopted.quantity = D("5");
    EXPECT_FALSE(via_update.OnOrderUpdate(adopted));
    EXPECT_EQ(*via_update.FreeCash(context), D("200"));  // 300 - 5 x 20
    EXPECT_EQ(*via_update.Equity(context), D("300"));

    // Fail-closed when Place had no LastClose and LastClose is still absent.
    SpotBook no_price({"B/USD"}, Timeframe::kD1, {}, D("300"));
    ASSERT_TRUE(no_price.Place(context, "B/USD", Side::kBuy, D("5")));
    EXPECT_FALSE(no_price.FreeCash(context).has_value());
    EXPECT_FALSE(no_price.Equity(context).has_value());
}

// Under the runner, B_self is the runner's own reserve for the book's buys
// (R_i(Q)), at the runner's price, not the book's last close: so a book alone
// on the account values itself at H + total, as before allocations, however
// the two prices differ while a market buy is open.
TEST(SpotBook, TakesItsOpenBuyReserveFromTheRunnerWhenItHasOne) {
    BookContext context;
    context.Price("A/USD", "15");
    context.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};
    SpotBook book({"A/USD"}, Timeframe::kD1);
    ASSERT_TRUE(book.Place(context, "A/USD", Side::kBuy, D("10")));

    // The runner holds back 10 x 15.5 (the latest quote) and deducts it.
    context.own_reserve = D("155");
    context.venue.balances = {{"USD", D("1000"), D("845"), D("155")}};
    EXPECT_EQ(*book.Equity(context), D("1000"));  // 0 + 155 + 845
    EXPECT_EQ(*book.FreeCash(context), D("845"));

    // Without it, the book's own figure at the last close drifts by 5.
    context.own_reserve.reset();
    EXPECT_EQ(*book.Equity(context), D("995"));  // 0 + 150 + 845

    // A buy the runner cannot price yet: the book cannot size.
    context.own_reserve = types::MakeError(types::ErrorCategory::kNotFound,
                                           "an open USD buy has no price");
    EXPECT_FALSE(book.Equity(context).has_value());
}

// A buy the venue reports filled before its fills arrive has left both the
// runner's reserve and the cash, and is not in the holdings yet: the book
// counts it itself at the last close until the fills come, so its equity
// neither drops nor its budgeted free cash rises in between.
TEST(SpotBook, CountsABuyFilledAheadOfItsFillsUnderTheRunner) {
    BookContext context;
    context.Price("A/USD", "15");
    context.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};
    context.venue.ack_state = types::OrderState::kFilled;
    SpotBook book({"A/USD"}, Timeframe::kD1, {}, D("400"));
    const auto id = book.Place(context, "A/USD", Side::kBuy, D("10"));
    ASSERT_TRUE(id);

    // Paid 150; the runner reserves nothing for an order already filled.
    context.own_reserve = D("0");
    context.venue.balances = {{"USD", D("850"), D("850"), D("0")}};
    EXPECT_EQ(*book.Equity(context), D("400"));    // 0 + 150 + 250
    EXPECT_EQ(*book.FreeCash(context), D("250"));  // 400 - 150

    // Half its fills come: 5 held at 15, 5 still unseen.
    types::Fill fill = FillOf(id->c_str(), Side::kBuy, "5");
    fill.price = D("15");
    book.OnFill(fill);
    EXPECT_EQ(*book.Equity(context), D("400"));
    EXPECT_EQ(*book.FreeCash(context), D("250"));

    // The rest: all held, nothing unseen.
    book.OnFill(fill);
    EXPECT_EQ(*book.Equity(context), D("400"));
    EXPECT_EQ(*book.FreeCash(context), D("250"));

    // Active partial fill observed via Reconcile() (4 of 10 filled on the
    // venue before OnFill arrives; runner reserves remaining 6 x 15 = 90).
    context.venue.ack_state = types::OrderState::kNew;
    context.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};
    SpotBook recon_book({"A/USD"}, Timeframe::kD1, {}, D("400"));
    const auto rid = recon_book.Place(context, "A/USD", Side::kBuy, D("10"));
    ASSERT_TRUE(rid);
    types::OrderStatus partial;
    partial.order_id = *rid;
    partial.symbol = "A/USD";
    partial.side = Side::kBuy;
    partial.type = types::OrderType::kMarket;
    partial.state = types::OrderState::kPartiallyFilled;
    partial.quantity = D("10");
    partial.filled_quantity = D("4");
    context.venue.order_states[*rid] = partial;
    context.own_reserve = D("90");
    context.venue.balances = {{"USD", D("940"), D("850"), D("90")}};
    EXPECT_TRUE(recon_book.Reconcile(context).empty());
    EXPECT_EQ(*recon_book.Equity(context), D("400"));
    EXPECT_EQ(*recon_book.FreeCash(context), D("250"));

    // Unanswered buy promoted while already kPartiallyFilled (both via
    // Reconcile() and via OnOrderUpdate()) preserves the unseen 4 x 15 = 60.
    for (bool via_reconcile : {true, false}) {
        BookContext pctx;
        pctx.Price("A/USD", "15");
        pctx.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};
        pctx.venue.reject_category = types::ErrorCategory::kTimeout;
        SpotBook pbook({"A/USD"}, Timeframe::kD1, {}, D("400"));
        EXPECT_FALSE(pbook.Place(pctx, "A/USD", Side::kBuy, D("10")));
        pctx.venue.reject_category.reset();

        types::OrderStatus prom = partial;
        prom.order_id = "unans-1";
        if (via_reconcile) {
            pctx.venue.open_orders = {prom};
            EXPECT_TRUE(pbook.Reconcile(pctx).empty());
        } else {
            EXPECT_FALSE(pbook.OnOrderUpdate(prom));
        }
        pctx.own_reserve = D("90");
        pctx.venue.balances = {{"USD", D("940"), D("850"), D("90")}};
        EXPECT_EQ(*pbook.Equity(pctx), D("400"));
        EXPECT_EQ(*pbook.FreeCash(pctx), D("250"));
    }

    // Active kNew order whose fill is queued in the runner
    // (Context::VenueFilled reports 6 of 10 filled before OnFill or Reconcile
    // runs; runner reserves remaining 4 x 15 = 60).
    BookContext qctx;
    qctx.Price("A/USD", "15");
    qctx.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};
    SpotBook qbook({"A/USD"}, Timeframe::kD1, {}, D("400"));
    const auto qid = qbook.Place(qctx, "A/USD", Side::kBuy, D("10"));
    ASSERT_TRUE(qid);
    qctx.venue_filled[*qid] = D("6");
    qctx.own_reserve = D("60");
    qctx.venue.balances = {{"USD", D("910"), D("850"), D("60")}};
    EXPECT_EQ(*qbook.Equity(qctx), D("400"));
    EXPECT_EQ(*qbook.FreeCash(qctx), D("250"));
}

TEST(SpotBook, AllocationShrinksOnLossesCapsProfitsAndCountsAdoptedHoldings) {
    BookContext context;
    context.Price("A/USD", "10");
    context.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};

    SpotBook book({"A/USD"}, Timeframe::kD1, {}, D("400"));
    // Buy 20 A/USD at 10 (spent = 200, held = 200).
    book.OnFill(FillOf("b1", Side::kBuy, "20"));
    context.venue.balances = {{"USD", D("800"), D("800"), D("0")}};
    EXPECT_EQ(*book.FreeCash(context), D("200"));
    EXPECT_EQ(*book.Equity(context), D("400"));

    // Price falls to 6 (held = 120, unrealized loss = 80): FreeCash stays 200
    // (does not refill 80 from the 800 USD account), and Equity is 320.
    context.Price("A/USD", "6");
    EXPECT_EQ(*book.FreeCash(context), D("200"));
    EXPECT_EQ(*book.Equity(context), D("320"));

    // Sell all 20 A/USD at 6 with a 5 USD quote fee (spent = 200 - 120 + 5 =
    // 85 realized loss): FreeCash and Equity stay at 400 - 85 = 315.
    types::Fill loss_sell = FillOf("s1", Side::kSell, "20", "5", "USD");
    loss_sell.price = D("6");
    book.OnFill(loss_sell);
    context.venue.balances = {{"USD", D("915"), D("915"), D("0")}};
    EXPECT_EQ(*book.FreeCash(context), D("315"));
    EXPECT_EQ(*book.Equity(context), D("315"));

    // Reconcile/OnOrderUpdate closing a buy ahead of OnFill holds its spent
    // place via mCounted so FreeCash does not spike before OnFill arrives.
    context.Price("A/USD", "10");
    const auto cid = book.Place(context, "A/USD", Side::kBuy, D("10"));
    ASSERT_TRUE(cid);
    types::OrderStatus closed;
    closed.order_id = *cid;
    closed.symbol = "A/USD";
    closed.side = Side::kBuy;
    closed.type = types::OrderType::kMarket;
    closed.state = types::OrderState::kFilled;
    closed.quantity = D("10");
    closed.filled_quantity = D("10");
    closed.average_fill_price = D("10");
    EXPECT_TRUE(book.OnOrderUpdate(closed).has_value());
    context.venue.balances = {{"USD", D("815"), D("815"), D("0")}};
    EXPECT_EQ(*book.FreeCash(context), D("215"));  // 400 - (85 + 100)
    EXPECT_EQ(*book.Equity(context), D("315"));    // 100 + 215
    book.OnFill(FillOf(cid->c_str(), Side::kBuy, "10"));
    EXPECT_EQ(*book.FreeCash(context), D("215"));
    EXPECT_EQ(*book.Equity(context), D("315"));

    // Cumulative net losses reaching >= 400 exhaust allocation completely,
    // leaving sibling cash in the account untouched.
    types::Fill wipe_buy = FillOf("b2", Side::kBuy, "31.5");
    wipe_buy.price = D("10");
    book.OnFill(wipe_buy);
    types::Fill wipe_sell = FillOf("s2", Side::kSell, "41.5");
    wipe_sell.price = D("2");
    book.OnFill(wipe_sell);  // spent = 85 + 100 + 315 - 83 = 417 >= 400
    context.venue.balances = {{"USD", D("583"), D("583"), D("0")}};
    EXPECT_EQ(*book.FreeCash(context), D("0"));
    EXPECT_EQ(*book.Equity(context), D("0"));

    // Realized profits do not raise the cap above allocation = 400, while
    // cushioning subsequent losses up to cumulative net-zero spent.
    BookContext pctx;
    pctx.Price("A/USD", "10");
    pctx.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};
    SpotBook winning({"A/USD"}, Timeframe::kD1, {}, D("400"));
    winning.OnFill(FillOf("wb1", Side::kBuy, "20"));
    types::Fill win_sell = FillOf("ws1", Side::kSell, "20");
    win_sell.price = D("15");
    winning.OnFill(win_sell);  // spent = -100 (realized profit of 100)
    pctx.venue.balances = {{"USD", D("1100"), D("1100"), D("0")}};
    EXPECT_EQ(*winning.FreeCash(pctx), D("400"));
    EXPECT_EQ(*winning.Equity(pctx), D("400"));
    winning.OnFill(FillOf("wb2", Side::kBuy, "20"));
    types::Fill loss_after = FillOf("ws2", Side::kSell, "20");
    loss_after.price = D("3");
    winning.OnFill(loss_after);  // -100 + (200 - 60) = +40 net loss
    pctx.venue.balances = {{"USD", D("960"), D("960"), D("0")}};
    EXPECT_EQ(*winning.FreeCash(pctx), D("360"));
    EXPECT_EQ(*winning.Equity(pctx), D("360"));

    // AdoptHoldings counts adopted coins at startup price (or first seen close
    // if bars were absent at AdoptHoldings) against allocation.
    BookContext actx;
    actx.venue.balances = {{"USD", D("1000"), D("1000"), D("0")},
                           {"A", D("10"), D("10"), D("0")}};
    SpotBook adopted({"A/USD"}, Timeframe::kD1, {}, D("400"));
    adopted.AdoptHoldings(actx, true);
    EXPECT_FALSE(adopted.FreeCash(actx).has_value());
    actx.Price("A/USD", "12");  // locks in 10 x 12 = 120
    EXPECT_EQ(*adopted.FreeCash(actx), D("280"));
    EXPECT_EQ(*adopted.Equity(actx), D("400"));
    types::Fill adopt_sell = FillOf("as1", Side::kSell, "10");
    adopt_sell.price = D("7");  // 50 loss on adopted holding -> spent = 50
    adopted.OnFill(adopt_sell);
    actx.venue.balances = {{"USD", D("1070"), D("1070"), D("0")}};
    EXPECT_EQ(*adopted.FreeCash(actx), D("350"));
    EXPECT_EQ(*adopted.Equity(actx), D("350"));

    // Unpriced adopted coin sold before any bar arrives recovers cleanly
    // instead of leaving NetQuoteSpent permanently nullopt.
    BookContext unpriced_sold_ctx;
    unpriced_sold_ctx.venue.balances = {{"USD", D("1000"), D("1000"), D("0")},
                                        {"A", D("10"), D("10"), D("0")}};
    SpotBook unpriced_sold({"A/USD"}, Timeframe::kD1, {}, D("400"));
    unpriced_sold.AdoptHoldings(unpriced_sold_ctx, true);
    EXPECT_FALSE(unpriced_sold.FreeCash(unpriced_sold_ctx).has_value());
    types::Fill immediate_sell = FillOf("us1", Side::kSell, "10");
    immediate_sell.price = D("12");
    unpriced_sold.OnFill(immediate_sell);
    unpriced_sold_ctx.venue.balances = {{"USD", D("1120"), D("1120"), D("0")}};
    EXPECT_EQ(*unpriced_sold.FreeCash(unpriced_sold_ctx), D("400"));
    EXPECT_EQ(*unpriced_sold.Equity(unpriced_sold_ctx), D("400"));

    // Base-asset buy fee, mCounted sell ahead of OnFill (with zero
    // average_fill_price falling back to placed_price), and max(held, *spent)
    // crossover across realized loss + unrealized gain.
    BookContext xctx;
    xctx.Price("A/USD", "10");
    xctx.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};
    SpotBook xbook({"A/USD"}, Timeframe::kD1, {}, D("400"));
    // Buy 10 A/USD @ 10 with 0.2 A base fee: spent = 100, held = 9.8 x 10 = 98.
    xbook.OnFill(FillOf("xb1", Side::kBuy, "10", "0.2", "A"));
    xctx.venue.balances = {{"USD", D("900"), D("900"), D("0")}};
    EXPECT_EQ(*xbook.FreeCash(xctx), D("300"));  // 400 - max(98, 100)
    EXPECT_EQ(*xbook.Equity(xctx), D("398"));    // 98 + 300

    // Close a sell of 9.8 A/USD at placed_price = 5 via OnOrderUpdate with
    // average_fill_price = 0 (falls back to placed_price = 5) ahead of OnFill:
    // spent = 100 - 49 = 51 realized loss -> FreeCash = 349 before & after.
    xctx.Price("A/USD", "5");
    const auto sid = xbook.Place(xctx, "A/USD", Side::kSell, D("9.8"));
    ASSERT_TRUE(sid);
    types::OrderStatus sclosed;
    sclosed.order_id = *sid;
    sclosed.symbol = "A/USD";
    sclosed.side = Side::kSell;
    sclosed.type = types::OrderType::kMarket;
    sclosed.state = types::OrderState::kFilled;
    sclosed.quantity = D("9.8");
    sclosed.filled_quantity = D("9.8");
    sclosed.average_fill_price = D("0");
    EXPECT_TRUE(xbook.OnOrderUpdate(sclosed).has_value());
    xctx.venue.balances = {{"USD", D("949"), D("949"), D("0")}};
    EXPECT_EQ(*xbook.FreeCash(xctx), D("349"));
    EXPECT_EQ(*xbook.Equity(xctx), D("349"));
    types::Fill sfill = FillOf(sid->c_str(), Side::kSell, "9.8");
    sfill.price = D("5");
    xbook.OnFill(sfill);
    EXPECT_EQ(*xbook.FreeCash(xctx), D("349"));
    EXPECT_EQ(*xbook.Equity(xctx), D("349"));

    // Prior realized loss (spent = 51) + new buy of 10 @ 10 (spent = 151,
    // held = 100 -> FreeCash = 249, Equity = 349); when A appreciates to 20
    // (held = 200 > spent = 151), committed crosses over to held = 200 ->
    // FreeCash = 200, Equity = 400 (capped at allocation).
    xctx.Price("A/USD", "10");
    xbook.OnFill(FillOf("xb2", Side::kBuy, "10"));
    xctx.venue.balances = {{"USD", D("849"), D("849"), D("0")}};
    EXPECT_EQ(*xbook.FreeCash(xctx), D("249"));
    EXPECT_EQ(*xbook.Equity(xctx), D("349"));
    xctx.Price("A/USD", "20");
    EXPECT_EQ(*xbook.FreeCash(xctx), D("200"));
    EXPECT_EQ(*xbook.Equity(xctx), D("400"));
}

// A saved paper account: what its fills left held is the book's, and the
// cash they spent, the losses included, is off the allocation.
TEST(SpotBook, ResumeAccountCountsItsHoldingsAndWhatTheySpent) {
    BookContext context;
    context.Price("A/USD", "10");
    context.venue.balances = {{"USD", D("1000"), D("1000"), D("0")}};
    trading::PaperAccountState account;
    account.positions = {{"A/USD", D("3"), D("10"), D("-4")},
                         {"B/USD", D("0"), D("0"), D("-6")},
                         {"Z/USD", D("5"), D("1"), D("0")}};
    SpotBook book({"A/USD", "B/USD"}, Timeframe::kD1, "USD", D("100"));
    book.ResumeAccount(context, account);
    EXPECT_EQ(book.Held("A/USD"), D("3"));
    EXPECT_EQ(book.Held("B/USD"), D("0"));
    // 30 held at cost and 10 lost: 60 of the 100 left.
    EXPECT_EQ(*book.FreeCash(context), D("60"));
}

}  // namespace
}  // namespace kestrel::strategy
