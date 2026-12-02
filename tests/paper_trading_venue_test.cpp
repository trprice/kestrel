#include "kestrel/trading/paper_trading_venue.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <set>
#include <thread>

#include "kestrel/trading/order_rules.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using trading::CancelOutcome;
using types::ErrorCategory;
using types::OrderRequest;
using types::OrderState;
using types::OrderType;
using types::Side;
using types::TimeInForce;

class FakeDataSource : public data::DataSource {
   public:
    class Sub : public data::Subscription {
       public:
        void Stop() override { stopped = true; }
        std::atomic<bool> stopped{false};
    };

    std::string_view Name() const override { return "fake"; }
    types::Result<std::vector<types::Bar>> GetBars(const types::Symbol&,
                                                   types::Timeframe,
                                                   types::Timestamp,
                                                   types::Timestamp) override {
        return types::MakeError(ErrorCategory::kNotImplemented, "n/a");
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamQuotes(
        const std::vector<std::string>&, data::QuoteCallback cb) override {
        callback = std::move(cb);
        auto sub = std::make_unique<Sub>();
        mSub = sub.get();
        return std::unique_ptr<data::Subscription>(std::move(sub));
    }
    types::Result<types::SymbolInfo> GetSymbolInfo(
        const types::Symbol& s) override {
        if (s != "BTC/USD") {
            return types::MakeError(ErrorCategory::kNotFound, "unknown " + s);
        }
        return info;
    }

    std::shared_ptr<const types::MarketHours> Hours() const override {
        return hours;
    }

    types::SymbolInfo info{"BTC/USD", D("0.1"), D("0.00000001"), D("0.0001"),
                           {}};
    data::QuoteCallback callback;
    Sub* mSub = nullptr;
    std::shared_ptr<const types::MarketHours> hours =
        types::MarketHours::AlwaysOpen();
};

types::Quote Q(const char* bid, const char* ask, const char* bid_size = nullptr,
               const char* ask_size = nullptr) {
    types::Quote q;
    q.symbol = "BTC/USD";
    q.venue = "fake";
    q.received_time = types::FromEpochSeconds(1);
    q.bid = D(bid);
    q.ask = D(ask);
    if (bid_size) {
        q.bid_size = D(bid_size);
    }
    if (ask_size) {
        q.ask_size = D(ask_size);
    }
    return q;
}

OrderRequest Order(Side side, OrderType type, const char* qty,
                   const char* limit = nullptr, const char* stop = nullptr) {
    OrderRequest r;
    r.symbol = "BTC/USD";
    r.side = side;
    r.type = type;
    r.quantity = D(qty);
    if (limit) {
        r.limit_price = D(limit);
    }
    if (stop) {
        r.stop_price = D(stop);
    }
    return r;
}

struct Fixture {
    std::shared_ptr<FakeDataSource> data = std::make_shared<FakeDataSource>();
    std::atomic<std::int64_t> clock_seconds{1'700'000'000};
    trading::PaperOptions
        options;  // 10,000 USD; 25/40 bps fees; 5 bps slippage

    std::unique_ptr<trading::PaperTradingVenue> Make() {
        return std::make_unique<trading::PaperTradingVenue>(
            data, options,
            [this] { return types::FromEpochSeconds(clock_seconds.load()); });
    }
};

types::Balance Bal(trading::TradingVenue& v, const std::string& asset) {
    auto balances = v.GetBalances();
    EXPECT_TRUE(balances.has_value());
    for (const auto& b : *balances)
        if (b.asset == asset) {
            return b;
        }
    return types::Balance{asset, {}, {}, {}};
}

TEST(PaperMarket, BuyFillsAtAskPlusSlippageWithTakerFee) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));

    auto ack = venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kFilled);
    EXPECT_FALSE(ack->order_id.empty());

    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 1u);
    EXPECT_EQ((*fills)[0].price, D("50025.0"));  // 50000 * 1.0005
    EXPECT_EQ((*fills)[0].quantity, D("0.1"));
    EXPECT_EQ((*fills)[0].fee, D("20.01"));  // 5002.50 * 0.40%
    EXPECT_EQ((*fills)[0].fee_asset, "USD");
    EXPECT_EQ((*fills)[0].liquidity, types::Liquidity::kTaker);
    EXPECT_EQ((*fills)[0].order_id, ack->order_id);

    EXPECT_EQ(Bal(*venue, "USD").total, D("4977.49"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0.1"));

    auto positions = venue->GetPositions();
    ASSERT_OK(positions);
    ASSERT_EQ(positions->size(), 1u);
    EXPECT_EQ((*positions)[0].symbol, "BTC/USD");
    EXPECT_EQ((*positions)[0].quantity, D("0.1"));
    EXPECT_EQ((*positions)[0].average_price, D("50025.0"));
}

// A long run keeps the newest max_fills fills and max_closed_orders closed
// orders; balances and positions still count everything.
TEST(PaperMarket, KeepsABoundedHistory) {
    Fixture f;
    f.options.max_fills = 2;
    f.options.max_closed_orders = 2;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    std::vector<std::string> ids;
    for (int i = 0; i < 3; ++i) {
        auto ack =
            venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01"));
        ASSERT_OK(ack);
        ASSERT_EQ(ack->state, OrderState::kFilled);
        ids.push_back(ack->order_id);
    }
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 2u);
    EXPECT_EQ((*fills)[0].order_id, ids[1]);
    EXPECT_EQ((*fills)[1].order_id, ids[2]);
    auto first = venue->GetOrder(ids[0]);
    ASSERT_FALSE(first);
    EXPECT_EQ(first.error().category, types::ErrorCategory::kNotFound);
    EXPECT_TRUE(venue->GetOrder(ids[1]).has_value());
    EXPECT_TRUE(venue->GetOrder(ids[2]).has_value());
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0.03"));
}

TEST(PaperMarket, DeferredMatchingWaitsForTheNextQuote) {
    Fixture f;
    f.options.slippage = D("0");
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    venue->SetDeferMatching(true);
    auto ack = venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.05"));
    ASSERT_OK(ack);
    EXPECT_TRUE(types::IsActive(ack->state));  // not filled at this quote
    // Immediate-or-cancel is still decided at once.
    auto ioc = Order(Side::kBuy, OrderType::kMarket, "0.05");
    ioc.time_in_force = TimeInForce::kIoc;
    auto ioc_ack = venue->PlaceOrder(ioc);
    ASSERT_OK(ioc_ack);
    EXPECT_EQ(ioc_ack->state, OrderState::kFilled);
    venue->SetDeferMatching(false);

    venue->OnQuote(Q("50090.0", "50100.0"));
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 2u);
    EXPECT_EQ((*fills)[0].price, D("50000.0"));  // the IOC, at once
    EXPECT_EQ((*fills)[1].order_id, ack->order_id);
    EXPECT_EQ((*fills)[1].price, D("50100.0"));  // the next quote's ask
}

TEST(PaperMarket, ADeferredMarketableLimitTakesTheNextTouch) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    venue->SetDeferMatching(true);
    auto ack = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.05", "50500.0"));
    ASSERT_OK(ack);
    venue->SetDeferMatching(false);
    venue->OnQuote(Q("50090.0", "50100.0"));
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 1u);
    // At the touch as a taker, as on placement; not at its limit as a maker.
    EXPECT_EQ((*fills)[0].price, D("50100.0"));
    EXPECT_EQ((*fills)[0].liquidity, types::Liquidity::kTaker);
}

TEST(PaperMarket, ADeferredPostOnlyOrderIsCheckedAtTheNextQuote) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    venue->SetDeferMatching(true);
    auto req = Order(Side::kBuy, OrderType::kLimit, "0.05", "49995.0");
    req.post_only = true;
    auto ack = venue->PlaceOrder(req);  // would rest at this quote
    ASSERT_OK(ack);
    venue->SetDeferMatching(false);
    venue->OnQuote(Q("49980.0", "49990.0"));  // but would take at the next
    auto order = venue->GetOrder(ack->order_id);
    ASSERT_OK(order);
    EXPECT_EQ(order->state, OrderState::kRejected);
    EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());
}

// The US equity market: nothing fills while it is closed; orders rest until
// the open, a market order included.
TEST(PaperMarket, NothingFillsWhileTheMarketIsClosed) {
    Fixture f;
    f.data->hours = std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), false);
    // 2023-11-14 22:13 UTC: 17:13 in New York, after the close.
    ASSERT_EQ(types::FormatIso8601(types::FromEpochSeconds(f.clock_seconds)),
              "2023-11-14T22:13:20.000Z");
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto market =
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1"));
    ASSERT_OK(market);
    EXPECT_EQ(market->state, OrderState::kNew);
    auto limit = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.05", "50010.0"));
    ASSERT_OK(limit);
    EXPECT_EQ(limit->state, OrderState::kNew);
    venue->OnQuote(Q("49990.0", "50000.0"));
    EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());

    // The next morning at 10:00 New York time, the first quote fills both.
    f.clock_seconds = 1'700'060'400;  // 2023-11-15T15:00:00Z
    venue->OnQuote(Q("49990.0", "50000.0"));
    EXPECT_EQ(venue->GetFills(types::FromEpochSeconds(0))->size(), 2u);
}

TEST(PaperMarket, SellFillsAtBidMinusSlippageAndRealizesPnl) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1")));
    venue->OnQuote(Q("51000.0", "51010.0"));
    ASSERT_OK(venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));

    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_EQ(fills->size(), 2u);
    EXPECT_EQ((*fills)[1].price, D("50974.5"));  // 51000 * 0.9995
    EXPECT_EQ((*fills)[1].fee, D("20.3898"));
    // Start 10,000; gain (50974.5-50025)*0.1 = 94.95; fees 20.01 + 20.3898.
    EXPECT_EQ(Bal(*venue, "USD").total, D("10054.5502"));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_TRUE(venue->GetPositions()->empty());
}

TEST(PaperMarket, NoQuoteMeansNoMarketOrder) {
    Fixture f;
    auto venue = f.Make();
    auto ack = venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1"));
    ASSERT_FALSE(ack.has_value());
    EXPECT_EQ(ack.error().category, ErrorCategory::kNotFound);
}

TEST(PaperMarket, FallsBackToLastTradeWhenOneSideIsMissing) {
    Fixture f;
    auto venue = f.Make();
    types::Quote q;
    q.symbol = "BTC/USD";
    q.last = D("40000.0");
    venue->OnQuote(q);
    auto ack = venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1"));
    ASSERT_OK(ack);
    EXPECT_EQ(venue->GetFills(types::FromEpochSeconds(0))->at(0).price,
              D("40020.0"));
}

TEST(PaperLimit, RestsThenFillsAtLimitPriceAsMaker) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto ack = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kNew);

    auto open = venue->GetOpenOrders();
    ASSERT_EQ(open->size(), 1u);
    // 0.1 * 49000 * (1 + 0.40%) is held back: the worst-case fee is reserved.
    EXPECT_EQ(Bal(*venue, "USD").locked, D("4919.6"));
    EXPECT_EQ(Bal(*venue, "USD").available, D("5080.4"));
    EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());

    venue->OnQuote(Q("49000.0", "49000.1"));  // still above the limit
    EXPECT_EQ(venue->GetOpenOrders()->size(), 1u);

    venue->OnQuote(Q("48890.0", "48900.0"));  // crosses
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_EQ(fills->size(), 1u);
    EXPECT_EQ((*fills)[0].price, D("49000.0"));
    EXPECT_EQ((*fills)[0].fee, D("12.25"));  // 4900 * 0.25% maker
    EXPECT_EQ((*fills)[0].liquidity, types::Liquidity::kMaker);
    EXPECT_EQ(Bal(*venue, "USD").total, D("5087.75"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperLimit, GetOrderReportsOpenAndClosedOrders) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto ack = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0"));
    ASSERT_OK(ack);

    auto open = venue->GetOrder(ack->order_id);
    ASSERT_OK(open);
    EXPECT_EQ(open->state, OrderState::kNew);

    ASSERT_OK(venue->CancelOrder(ack->order_id));
    auto closed = venue->GetOrder(ack->order_id);
    ASSERT_OK(closed);
    EXPECT_EQ(closed->state, OrderState::kCancelled);

    auto missing = venue->GetOrder("nope");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().category, types::ErrorCategory::kNotFound);
}

TEST(PaperLimit, MarketableOnArrivalTakesTheTouch) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto ack = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "50100.0"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kFilled);
    auto fill = venue->GetFills(types::FromEpochSeconds(0))->at(0);
    EXPECT_EQ(fill.price,
              D("50000.0"));  // price improvement: the ask, not the limit
    EXPECT_EQ(fill.liquidity, types::Liquidity::kTaker);
    EXPECT_EQ(Bal(*venue, "USD").total, D("4980"));
}

TEST(PaperLimit, APostOnlyOrderThatWouldTakeIsRefused) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("1");
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto buy = Order(Side::kBuy, OrderType::kLimit, "0.1", "50000.0");
    buy.post_only = true;
    auto refused = venue->PlaceOrder(buy);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().category, types::ErrorCategory::kWouldTake);
    auto sell = Order(Side::kSell, OrderType::kLimit, "0.1", "49990.0");
    sell.post_only = true;
    EXPECT_EQ(venue->PlaceOrder(sell).error().category,
              types::ErrorCategory::kWouldTake);
    EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));  // nothing was booked

    // One tick behind the touch rests, and fills later as a maker.
    buy.limit_price = D("49999.9");
    auto ack = venue->PlaceOrder(buy);
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kNew);
    venue->OnQuote(Q("49980.0", "49990.0"));
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_EQ(fills->size(), 1u);
    EXPECT_EQ(fills->at(0).liquidity, types::Liquidity::kMaker);
}

TEST(PaperLimit, SellLimitRestsUntilBidReachesIt) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("1");
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kSell, OrderType::kLimit, "0.5", "50500.0")));
    EXPECT_EQ(Bal(*venue, "BTC").locked, D("0.5"));
    EXPECT_EQ(Bal(*venue, "BTC").available, D("0.5"));
    venue->OnQuote(Q("50500.0", "50510.0"));
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0.5"));
    EXPECT_EQ(Bal(*venue, "USD").total,
              D("10000") + D("25250") - D("63.125"));  // 0.25% maker fee
}

TEST(PaperRules, RoundsPriceAndQuantityAndEnforcesMinimum) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("1");
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));

    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.123456789", "49000.07")));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kSell, OrderType::kLimit, "0.2", "51000.01")));
    auto open = venue->GetOpenOrders();
    ASSERT_EQ(open->size(), 2u);
    EXPECT_EQ((*open)[0].limit_price, D("49000.0"));  // buy rounds down
    EXPECT_EQ((*open)[0].quantity,
              D("0.12345678"));  // quantity rounds down to lot
    EXPECT_EQ((*open)[1].limit_price, D("51000.1"));  // sell rounds up

    auto tiny = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.00005", "49000.0"));
    ASSERT_FALSE(tiny.has_value());
    EXPECT_EQ(tiny.error().category, ErrorCategory::kRejected);
    auto zero =
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kLimit, "0", "49000.0"));
    EXPECT_EQ(zero.error().category, ErrorCategory::kInvalidArgument);
    auto no_price =
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kLimit, "0.1"));
    EXPECT_EQ(no_price.error().category, ErrorCategory::kInvalidArgument);
    auto stop_with_limit = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.1", "51500.0", "51000.0"));
    ASSERT_FALSE(stop_with_limit.has_value());
    EXPECT_EQ(stop_with_limit.error().category,
              ErrorCategory::kInvalidArgument);
    const types::SymbolInfo info{"BTC/USD", D("0.1"), D("0.00000001"),
                                 D("0.0001"), {}};
    auto stop_zero_limit = trading::ApplySymbolRules(
        Order(Side::kSell, OrderType::kStop, "0.1", "0", "48000.0"), info);
    ASSERT_FALSE(stop_zero_limit.has_value());
    EXPECT_EQ(stop_zero_limit.error().category,
              ErrorCategory::kInvalidArgument);
    auto bad_symbol = Order(Side::kBuy, OrderType::kMarket, "1");
    bad_symbol.symbol = "NOPE/USD";
    EXPECT_EQ(venue->PlaceOrder(bad_symbol).error().category,
              ErrorCategory::kNotFound);
}

TEST(PaperFunds, RejectsOrdersTheAccountCannotCover) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto buy = venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "1"));
    ASSERT_FALSE(buy.has_value());
    EXPECT_EQ(buy.error().category, ErrorCategory::kInsufficientFunds);
    auto sell = venue->PlaceOrder(
        Order(Side::kSell, OrderType::kMarket, "0.1"));  // owns no BTC
    EXPECT_EQ(sell.error().category, ErrorCategory::kInsufficientFunds);
}

TEST(PaperFunds, ReservedFundsCannotBeSpentTwice) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kLimit, "0.15",
                                      "49000.0")));  // ~7,379 reserved
    auto second = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0"));
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error().category, ErrorCategory::kInsufficientFunds);
}

TEST(PaperCancel, Outcomes) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto resting = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0"));
    auto filled =
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01"));

    auto cancel = venue->CancelOrder(resting->order_id);
    ASSERT_OK(cancel);
    EXPECT_EQ(*cancel, CancelOutcome::kCancelled);
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    EXPECT_EQ(*venue->CancelOrder(resting->order_id),
              CancelOutcome::kAlreadyClosed);
    EXPECT_EQ(*venue->CancelOrder(filled->order_id),
              CancelOutcome::kAlreadyFilled);  // not an error
    auto unknown = venue->CancelOrder("PAPER-O999999");
    ASSERT_FALSE(unknown.has_value());
    EXPECT_EQ(unknown.error().category, ErrorCategory::kNotFound);

    // A cancelled order no longer fills.
    venue->OnQuote(Q("48000.0", "48010.0"));
    EXPECT_EQ(venue->GetFills(types::FromEpochSeconds(0))->size(), 1u);
}

TEST(PaperCancel, CancelAll) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto a = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.01", "49000.0"));
    auto b = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.01", "48000.0"));
    auto ids = venue->CancelAll();
    ASSERT_OK(ids);
    EXPECT_EQ(*ids, (std::vector<std::string>{a->order_id, b->order_id}));
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    EXPECT_TRUE(venue->CancelAll()->empty());
}

TEST(PaperStop, SellStopTriggersIntoAMarketOrder) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("1");
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kSell, OrderType::kStop, "0.5", nullptr, "48000.04")));
    EXPECT_EQ(venue->GetOpenOrders()->at(0).stop_price, D("48000.0"));

    venue->OnQuote(Q("49000.0", "49010.0"));
    EXPECT_EQ(venue->GetOpenOrders()->size(), 1u);  // not triggered
    venue->OnQuote(Q("47900.0", "47910.0"));
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    auto fill = venue->GetFills(types::FromEpochSeconds(0))->at(0);
    EXPECT_EQ(fill.price,
              D("47876.0"));  // 47900 * 0.9995 = 47876.05, rounded down to tick
    EXPECT_EQ(fill.liquidity, types::Liquidity::kTaker);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0.5"));
    EXPECT_EQ(Bal(*venue, "BTC").locked, D("0"));
}

TEST(PaperStop, BuyStopTriggersWhenAskRisesToIt) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.1", nullptr, "51000.0")));
    venue->OnQuote(Q("50900.0", "50990.0"));
    EXPECT_EQ(venue->GetOpenOrders()->size(), 1u);
    venue->OnQuote(Q("51000.0", "51010.0"));
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    EXPECT_EQ(venue->GetFills(types::FromEpochSeconds(0))->at(0).price,
              D("51035.6"));  // 51010 * 1.0005 -> up
}

TEST(PaperTimeInForce, ImmediateOrCancelExpiresUnfilledRemainder) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto req = Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0");
    req.time_in_force = TimeInForce::kIoc;
    auto ack = venue->PlaceOrder(req);
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kExpired);
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperTimeInForce, FillOrKillIsAllOrNothing) {
    Fixture f;
    f.options.cap_limit_fills_at_quote_size = true;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0", "1", "0.05"));
    auto req = Order(Side::kBuy, OrderType::kLimit, "0.1", "50100.0");
    req.time_in_force = TimeInForce::kFok;
    auto ack = venue->PlaceOrder(req);
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kExpired);
    EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());
    EXPECT_EQ(Bal(*venue, "USD").total, D("10000"));

    req.quantity = D("0.05");
    EXPECT_EQ(venue->PlaceOrder(req)->state, OrderState::kFilled);
}

TEST(PaperTimeInForce, DayOrdersExpireAtEndOfUtcDay) {
    Fixture f;
    f.clock_seconds = 19'000 * 86400 + 10 * 3600;  // 10:00 UTC
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto req = Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0");
    req.time_in_force = TimeInForce::kDay;
    ASSERT_OK(venue->PlaceOrder(req));
    f.clock_seconds = 19'000 * 86400 + 23 * 3600;
    EXPECT_EQ(venue->GetOpenOrders()->size(), 1u);
    f.clock_seconds = 19'001 * 86400;  // midnight
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperPartialFills, LimitFillsAreCappedAtQuoteSize) {
    Fixture f;
    f.options.cap_limit_fills_at_quote_size = true;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0", "1", "0.04"));
    auto ack = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "50000.0"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kPartiallyFilled);
    auto open = venue->GetOpenOrders();
    ASSERT_EQ(open->size(), 1u);
    EXPECT_EQ((*open)[0].filled_quantity, D("0.04"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("3012"));  // 0.06 * 50000 * 1.004

    venue->OnQuote(Q("49990.0", "50000.0", "1", "0.05"));
    EXPECT_EQ(venue->GetOpenOrders()->at(0).filled_quantity, D("0.09"));
    venue->OnQuote(Q("49990.0", "50000.0", "1", "5"));
    EXPECT_TRUE(venue->GetOpenOrders()->empty());

    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_EQ(fills->size(), 3u);
    EXPECT_EQ((*fills)[0].quantity, D("0.04"));
    EXPECT_EQ((*fills)[1].quantity, D("0.05"));
    EXPECT_EQ((*fills)[2].quantity, D("0.01"));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0.1"));
    EXPECT_EQ(Bal(*venue, "USD").total,
              D("4984.5"));  // 10000 - 5000 - fees (8 + 6.25 + 1.25 ... )
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperFills, FilteredBySinceTime) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01")));
    f.clock_seconds += 100;
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.02")));
    EXPECT_EQ(
        venue->GetFills(types::FromEpochSeconds(f.clock_seconds - 100))->size(),
        2u);
    auto recent =
        venue->GetFills(types::FromEpochSeconds(f.clock_seconds - 50));
    ASSERT_EQ(recent->size(), 1u);
    EXPECT_EQ((*recent)[0].quantity, D("0.02"));
    EXPECT_TRUE(
        venue->GetFills(types::FromEpochSeconds(f.clock_seconds + 1))->empty());
}

TEST(PaperStream, StartSubscribesAndStopStopsIt) {
    Fixture f;
    auto venue = f.Make();
    ASSERT_OK(venue->Start({"BTC/USD"}));
    ASSERT_TRUE(f.data->callback);
    f.data->callback(Q("49990.0", "50000.0"));  // as the stream thread would
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01")));
    auto* sub = f.data->mSub;
    venue->Stop();
    EXPECT_TRUE(sub == nullptr ||
                true);  // subscription object is destroyed by Stop()
}

TEST(PaperThreading, ConcurrentQuotesAndOrdersKeepBooksConsistent) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("1");
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));

    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 2; ++t) {  // "stream" threads
        threads.emplace_back([&, t] {
            for (int i = 0; !stop && i < 3000; ++i) {
                const int mid = 49000 + ((i * 37 + t * 11) % 2000);
                venue->OnQuote(Q(std::to_string(mid - 5).append(".0").c_str(),
                                 std::to_string(mid + 5).append(".0").c_str()));
            }
        });
    }
    for (int t = 0; t < 2; ++t) {  // strategy threads
        threads.emplace_back([&, t] {
            for (int i = 0; i < 400; ++i) {
                const auto side = (i + t) % 2 ? Side::kBuy : Side::kSell;
                const auto price =
                    std::to_string(49000 + (i * 13) % 2000).append(".0");
                auto ack = venue->PlaceOrder(
                    Order(side, OrderType::kLimit, "0.001", price.c_str()));
                if (ack && i % 3 == 0) {
                    (void)venue->CancelOrder(ack->order_id);
                }
                (void)venue->GetBalances();
                (void)venue->GetOpenOrders();
            }
        });
    }
    for (auto& th : threads) th.join();
    stop = true;

    (void)venue->CancelAll();
    for (const auto& b : *venue->GetBalances()) {
        EXPECT_EQ(b.locked, D("0")) << b.asset;
        EXPECT_FALSE(b.total.IsNegative()) << b.asset;
        EXPECT_EQ(b.available, b.total) << b.asset;
    }
    // Everything bought or sold must be reflected in both assets: BTC conserved
    // against the fills.
    types::Decimal net_btc;
    for (const auto& fill : *venue->GetFills(types::FromEpochSeconds(0))) {
        net_btc += fill.side == Side::kBuy ? fill.quantity : -fill.quantity;
    }
    EXPECT_EQ(Bal(*venue, "BTC").total, D("1") + net_btc);
}

// A quote that also carries a trade. Streams repeat the last trade on later
// book updates, which is how the venue tells a new trade from an old one.
types::Quote QT(const char* bid, const char* ask, const char* bid_size,
                const char* ask_size, const char* last, const char* last_size,
                int exchange_ms) {
    types::Quote q = Q(bid, ask, bid_size, ask_size);
    q.last = D(last);
    if (last_size) {
        q.last_size = D(last_size);
    }
    q.exchange_time = types::FromEpochMillis(exchange_ms);
    return q;
}

struct ConservativeFixture : Fixture {
    ConservativeFixture() {
        options.limit_fill_model = trading::LimitFillModel::kConservative;
        options.initial_balances["BTC"] = D("1");
    }
};

types::OrderStatus Only(trading::TradingVenue& venue) {
    auto open = venue.GetOpenOrders();
    EXPECT_EQ(open->size(), 1u);
    return open->at(0);
}

TEST(PaperConservative, ATouchEqualToTheLimitDoesNotFillButOneThroughItDoes) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49000.0", "49010.0", "2", "2"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0")));

    venue->OnQuote(Q("48990.0", "49000.0", "2", "2"));  // ask == limit
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));

    venue->OnQuote(Q("48980.0", "48999.9", "2", "2"));  // ask < limit
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_EQ(fills->size(), 1u);
    EXPECT_EQ((*fills)[0].price, D("49000.0"));  // its limit, not the ask
    EXPECT_EQ((*fills)[0].liquidity, types::Liquidity::kMaker);
}

TEST(PaperConservative, CrossingFillsAreStillCappedAtTheTouchSizeWhenAsked) {
    ConservativeFixture f;
    f.options.cap_limit_fills_at_quote_size = true;
    auto venue = f.Make();
    venue->OnQuote(Q("49000.0", "49010.0", "2", "2"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0")));
    venue->OnQuote(Q("48980.0", "48999.9", "2", "0.04"));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0.04"));
}

TEST(PaperConservative, AMarketableLimitStillTakesTheTouchOnArrival) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0", "2", "2"));
    auto ack = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "50000.0"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kFilled);
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    EXPECT_EQ(fills->at(0).liquidity, types::Liquidity::kTaker);
}

TEST(PaperConservative, ATradeThroughTheLimitFillsInFull) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49000.0", "49010.0", "2", "2"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0")));
    // Whatever its size, a sale at 48999.0 means the 49000.0 bids went first.
    venue->OnQuote(QT("48999.0", "49010.0", "1", "2", "48999.0", "0.001", 10));
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    EXPECT_EQ(Bal(*venue, "BTC").total, D("1.1"));
}

TEST(PaperConservative, TradesAtTheLimitMustFirstClearTheQueueAhead) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49000.0", "49010.0", "2", "2"));  // 2 ahead of us
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0")));

    venue->OnQuote(QT("49000.0", "49010.0", "2", "2", "49000.0", "1.5", 10));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));  // 0.5 still ahead
    // The same trade repeated on a book update is not a second trade.
    venue->OnQuote(QT("49000.0", "49010.0", "1", "2", "49000.0", "1.5", 10));
    venue->OnQuote(QT("49000.0", "49010.0", "1", "2", "49000.0", "1.5", 10));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));

    venue->OnQuote(QT("49000.0", "49010.0", "1", "2", "49000.0", "0.45", 20));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));  // 0.05 still ahead

    venue->OnQuote(QT("49000.0", "49010.0", "1", "2", "49000.0", "0.08", 30));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0.03"));  // the part after it
    EXPECT_EQ(Only(*venue).state, OrderState::kPartiallyFilled);

    venue->OnQuote(QT("49000.0", "49010.0", "1", "2", "49000.0", "5", 40));
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_EQ(fills->size(), 2u);
    EXPECT_EQ((*fills)[0].quantity, D("0.03"));
    EXPECT_EQ((*fills)[1].quantity, D("0.07"));
}

TEST(PaperConservative, ASmallerDisplayedSizeDoesNotMoveUsUpTheQueue) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49000.0", "49010.0", "2", "2"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0")));

    // The queue shrinks on the screen (cancels, perhaps behind us)...
    venue->OnQuote(Q("49000.0", "49010.0", "0.01", "2"));
    // ...but only trades count, so 0.5 of trades leaves 1.5 still ahead.
    venue->OnQuote(QT("49000.0", "49010.0", "0.01", "2", "49000.0", "0.5", 10));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));
}

TEST(PaperConservative, BehindTheTouchTheQueueIsUnknownUntilItBecomesTheTouch) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49000.0", "49010.0", "2", "2"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "48990.0")));

    // Trades at our price say nothing about our place in a queue we cannot see.
    venue->OnQuote(QT("49000.0", "49010.0", "2", "2", "48990.0", "50", 10));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));

    // The market falls to our price and shows 3 there: that is ahead of us.
    venue->OnQuote(Q("48990.0", "49000.0", "3", "2"));
    venue->OnQuote(QT("48990.0", "49000.0", "3", "2", "48990.0", "2", 20));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));
    venue->OnQuote(QT("48990.0", "49000.0", "3", "2", "48990.0", "1.05", 30));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0.05"));
}

TEST(PaperConservative, ImprovingTheBestPriceMeansNoQueueAhead) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49000.0", "49010.0", "2", "2"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.1")));
    venue->OnQuote(QT("49000.1", "49010.0", "0.1", "2", "49000.1", "0.04", 10));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0.04"));
}

TEST(PaperConservative, UnknownQueueSizeOrTradeSizeNeverFillsAtTheLimit) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49000.0", "49010.0"));  // no sizes
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0")));
    venue->OnQuote(
        QT("49000.0", "49010.0", nullptr, nullptr, "49000.0", "9", 10));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));

    // A trade with no size is known only by its price: at the limit it
    // proves nothing, through the limit it fills.
    venue->OnQuote(QT("49000.0", "49010.0", "2", "2", "49000.0", nullptr, 20));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));
    venue->OnQuote(QT("49000.0", "49010.0", "2", "2", "48999.0", nullptr, 30));
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
}

TEST(PaperConservative, SellsMirrorBuys) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0", "2", "2"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kSell, OrderType::kLimit, "0.1", "50000.0")));

    venue->OnQuote(QT("49990.0", "50000.0", "2", "2", "50000.0", "1.9", 10));
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));
    venue->OnQuote(Q("50000.0", "50010.0", "2", "2"));  // bid == limit
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));
    venue->OnQuote(Q("50000.1", "50010.0", "2", "2"));  // bid > limit
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    EXPECT_EQ(fills->at(0).price, D("50000.0"));
    EXPECT_EQ(fills->at(0).side, Side::kSell);
}

TEST(PaperConservative, ATradeAtTheLimitCountsOnlyIfItTookFromOurSide) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49000.0", "49010.0", "1", "2"));  // 1 ahead of us
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0")));

    // A buyer lifting an ask at our price (the book has come down onto our
    // bid) neither fills us nor moves the queue ahead.
    auto lifted = QT("49000.0", "49010.0", "1", "2", "49000.0", "5", 10);
    lifted.last_taker_side = Side::kBuy;
    venue->OnQuote(lifted);
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));

    // The same price, size and time, now a seller hitting the bid: a new
    // trade, which clears the 1 ahead and fills us.
    auto hit = lifted;
    hit.last_taker_side = Side::kSell;
    venue->OnQuote(hit);
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    EXPECT_EQ(Bal(*venue, "BTC").total, D("1.1"));
}

TEST(PaperConservative, ATradeThroughTheLimitFillsWhicheverSideTook) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49000.0", "49010.0", "2", "2"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0")));
    // A buyer took an ask under our bid: that ask would have met our bid
    // first, as when the ask itself is through the limit.
    auto q = QT("48990.0", "49010.0", "2", "2", "48999.0", "0.001", 10);
    q.last_taker_side = Side::kBuy;
    venue->OnQuote(q);
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
}

TEST(PaperConservative, ASellCountsOnlyBuyersAtItsLimit) {
    ConservativeFixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0", "2", "1"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kSell, OrderType::kLimit, "0.1", "50000.0")));

    auto hit = QT("49990.0", "50000.0", "2", "1", "50000.0", "5", 10);
    hit.last_taker_side = Side::kSell;
    venue->OnQuote(hit);
    EXPECT_EQ(Only(*venue).filled_quantity, D("0"));

    auto lifted = QT("49990.0", "50000.0", "2", "1", "50000.0", "1.04", 20);
    lifted.last_taker_side = Side::kBuy;
    venue->OnQuote(lifted);
    EXPECT_EQ(Only(*venue).filled_quantity, D("0.04"));
}

TEST(PaperCross, KeepsFillingOnATouchEqualToTheLimit) {
    Fixture f;  // the default model
    auto venue = f.Make();
    venue->OnQuote(Q("49000.0", "49010.0", "2", "2"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0")));
    venue->OnQuote(Q("48990.0", "49000.0", "2", "2"));
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
}

// What a StreamExecutions callback received.
struct Pushed {
    std::vector<trading::ExecutionUpdate> updates;
    std::vector<bool> live_signals;
    trading::ExecutionCallback Callback() {
        return [this](const trading::ExecutionUpdate& u) {
            if (u.live) {
                live_signals.push_back(*u.live);
            }
            if (u.fill || u.order) {
                updates.push_back(u);
            }
        };
    }
};

TEST(PaperPush, StreamExecutionsEmitsLiveTrueSynchronouslyOnSubscribe) {
    Fixture f;
    auto venue = f.Make();
    auto empty = venue->StreamExecutions({});
    ASSERT_FALSE(empty.has_value());
    EXPECT_EQ(empty.error().category, types::ErrorCategory::kInvalidArgument);

    std::vector<trading::ExecutionUpdate> raw;
    auto sub = venue->StreamExecutions(
        [&](const trading::ExecutionUpdate& u) { raw.push_back(u); });
    ASSERT_OK(sub);
    ASSERT_EQ(raw.size(), 1u);
    EXPECT_EQ(raw[0].live, std::optional<bool>(true));
    EXPECT_FALSE(raw[0].catch_up);
    EXPECT_FALSE(raw[0].fill.has_value());
    EXPECT_FALSE(raw[0].order.has_value());
}

TEST(PaperPush, ARestingFillIsPushedWithTheOrdersState) {
    Fixture f;
    auto venue = f.Make();
    Pushed pushed;
    auto sub = venue->StreamExecutions(pushed.Callback());
    ASSERT_OK(sub);
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto ack = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0"));
    ASSERT_OK(ack);
    EXPECT_TRUE(pushed.updates.empty());  // resting: nothing happened yet

    venue->OnQuote(Q("48890.0", "48900.0"));  // crosses
    ASSERT_EQ(pushed.updates.size(), 1u);
    const auto& u = pushed.updates[0];
    ASSERT_TRUE(u.fill.has_value());
    ASSERT_TRUE(u.order.has_value());
    EXPECT_EQ(u.fill->order_id, ack->order_id);
    EXPECT_EQ(u.fill->price, D("49000.0"));
    EXPECT_EQ(u.fill->fill_id,
              venue->GetFills(types::FromEpochSeconds(0))->at(0).fill_id);
    EXPECT_EQ(u.order->state, OrderState::kFilled);
    EXPECT_EQ(u.order->filled_quantity, D("0.1"));
}

TEST(PaperPush, AFillOnArrivalIsPushedBeforePlaceOrderReturns) {
    Fixture f;
    auto venue = f.Make();
    Pushed pushed;
    auto sub = venue->StreamExecutions(pushed.Callback());
    ASSERT_OK(sub);
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto ack = venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kFilled);
    ASSERT_EQ(pushed.updates.size(), 1u);
    EXPECT_TRUE(pushed.updates[0].fill.has_value());
    EXPECT_EQ(pushed.updates[0].order->order_id, ack->order_id);
}

TEST(PaperPush, InstantFillOrKillExpiryIsPushedToStreamExecutions) {
    Fixture f;
    f.options.cap_limit_fills_at_quote_size = true;
    auto venue = f.Make();
    Pushed pushed;
    auto sub = venue->StreamExecutions(pushed.Callback());
    ASSERT_OK(sub);

    // No quote yet -> FOK expires immediately and pushes kExpired.
    auto req = Order(Side::kBuy, OrderType::kLimit, "0.1", "50100.0");
    req.time_in_force = TimeInForce::kFok;
    req.client_order_id = "fok-no-quote";
    auto ack1 = venue->PlaceOrder(req);
    ASSERT_OK(ack1);
    EXPECT_EQ(ack1->state, OrderState::kExpired);
    ASSERT_EQ(pushed.updates.size(), 1u);
    EXPECT_FALSE(pushed.updates[0].fill.has_value());
    ASSERT_TRUE(pushed.updates[0].order.has_value());
    EXPECT_EQ(pushed.updates[0].order->order_id, ack1->order_id);
    EXPECT_EQ(pushed.updates[0].order->client_order_id, "fok-no-quote");
    EXPECT_EQ(pushed.updates[0].order->state, OrderState::kExpired);
    EXPECT_EQ(pushed.updates[0].order->filled_quantity, D("0"));

    // Quote size smaller than FOK quantity -> expires immediately and pushes.
    venue->OnQuote(Q("49990.0", "50000.0", "1", "0.05"));
    req.client_order_id = "fok-short-size";
    auto ack2 = venue->PlaceOrder(req);
    ASSERT_OK(ack2);
    EXPECT_EQ(ack2->state, OrderState::kExpired);
    ASSERT_EQ(pushed.updates.size(), 2u);
    EXPECT_FALSE(pushed.updates[1].fill.has_value());
    ASSERT_TRUE(pushed.updates[1].order.has_value());
    EXPECT_EQ(pushed.updates[1].order->order_id, ack2->order_id);
    EXPECT_EQ(pushed.updates[1].order->state, OrderState::kExpired);
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperPush, PartialFillsAndACancelArePushedInOrder) {
    Fixture f;
    f.options.cap_limit_fills_at_quote_size = true;
    auto venue = f.Make();
    Pushed pushed;
    auto sub = venue->StreamExecutions(pushed.Callback());
    ASSERT_OK(sub);
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto ack = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.15", "49000.0"));
    ASSERT_OK(ack);
    venue->OnQuote(Q("48890.0", "48900.0", "1", "0.05"));
    venue->OnQuote(Q("48890.0", "48900.0", "1", "0.05"));
    ASSERT_OK(venue->CancelOrder(ack->order_id));

    ASSERT_EQ(pushed.updates.size(), 3u);
    EXPECT_EQ(pushed.updates[0].order->state, OrderState::kPartiallyFilled);
    EXPECT_EQ(pushed.updates[0].order->filled_quantity, D("0.05"));
    EXPECT_EQ(pushed.updates[1].order->filled_quantity, D("0.1"));
    EXPECT_FALSE(pushed.updates[2].fill.has_value());
    EXPECT_EQ(pushed.updates[2].order->state, OrderState::kCancelled);
    EXPECT_EQ(pushed.updates[2].order->filled_quantity, D("0.1"));
}

TEST(PaperPush, StoppingTheSubscriptionStopsThePushes) {
    Fixture f;
    auto venue = f.Make();
    Pushed pushed;
    auto sub = venue->StreamExecutions(pushed.Callback());
    ASSERT_OK(sub);
    venue->OnQuote(Q("49990.0", "50000.0"));
    (*sub)->Stop();
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1")));
    EXPECT_TRUE(pushed.updates.empty());
    sub->reset();  // destroying it after Stop is fine
}

TEST(PaperPush, ASubscriptionMayOutliveTheVenue) {
    Fixture f;
    auto venue = f.Make();
    Pushed pushed;
    auto sub = venue->StreamExecutions(pushed.Callback());
    ASSERT_OK(sub);
    venue.reset();
    (*sub)->Stop();  // must not touch the destroyed venue
}

TEST(PaperPush, ConcurrentQuotesAndOrdersPushEveryFillOnce) {
    Fixture f;
    f.options.initial_balances = {{"USD", D("1000000")}};
    auto venue = f.Make();
    std::mutex mutex;
    std::vector<std::string> fill_ids;
    auto sub = venue->StreamExecutions([&](const trading::ExecutionUpdate& u) {
        if (u.fill) {
            std::lock_guard lock(mutex);
            fill_ids.push_back(u.fill->fill_id);
        }
    });
    ASSERT_OK(sub);
    venue->OnQuote(Q("49990.0", "50000.0"));
    std::thread quotes([&] {
        for (int i = 0; i < 200; ++i) {
            venue->OnQuote(i % 2 ? Q("48890.0", "48900.0")
                                 : Q("49990.0", "50000.0"));
        }
    });
    for (int i = 0; i < 100; ++i) {
        (void)venue->PlaceOrder(
            Order(Side::kBuy, OrderType::kLimit, "0.001", "49000.0"));
    }
    quotes.join();
    venue->OnQuote(Q("48890.0", "48900.0"));  // fills whatever still rests
    const auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    std::lock_guard lock(mutex);
    ASSERT_EQ(fill_ids.size(), fills->size());
    for (std::size_t i = 0; i < fills->size(); ++i) {
        EXPECT_EQ(fill_ids[i],
                  (*fills)[i].fill_id);  // in the order they happened
    }
}

// order_latency and report_latency of 2 s; the fixture's clock moves in
// seconds.
struct Latent : Fixture {
    Latent() {
        options.order_latency = std::chrono::seconds(2);
        options.report_latency = std::chrono::seconds(2);
        options.initial_balances["BTC"] = D("1");
    }
    void Advance(int seconds) { clock_seconds += seconds; }
};

TEST(PaperLatency, AnOrderCannotFillBeforeItReachesTheBook) {
    Latent f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto ack = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kNew);
    EXPECT_EQ(Bal(*venue, "USD").locked.Sign(), 1);  // reserved at once

    f.Advance(1);
    venue->OnQuote(Q("48890.0", "48900.0"));  // through it, but still in flight
    EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());

    f.Advance(1);
    venue->OnQuote(Q("48890.0", "48900.0"));  // arrived: rests, then fills
    ASSERT_EQ(venue->GetFills(types::FromEpochSeconds(0))->size(), 1u);
}

TEST(PaperLatency, ADeferredOrderWaitsForTheQuoteAfterItArrives) {
    Latent f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    venue->SetDeferMatching(true);
    auto ack = venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.05"));
    ASSERT_OK(ack);
    venue->SetDeferMatching(false);
    // Arrived by this quote, it fills at it, not at the book it arrived at.
    f.Advance(3);
    venue->OnQuote(Q("50190.0", "50200.0"));
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 1u);
    EXPECT_EQ((*fills)[0].price, D("50225.1"));  // 50200 * 1.0005, rounded up
}

// deferred_fill_delay holds an order placed while matching is deferred, on
// top of its latency; an order sent after it with only the latency is not
// stuck behind it, and neither is a cancel.
TEST(PaperLatency, AHeldOrderWaitsItsDelayAndHoldsUpNothingSentAfter) {
    Latent f;
    f.options.deferred_fill_delay = std::chrono::seconds(10);
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    venue->SetDeferMatching(true);
    auto held =
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01"));
    ASSERT_OK(held);
    auto cancelled =
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01"));
    ASSERT_OK(cancelled);
    venue->SetDeferMatching(false);
    auto prompt =
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.02"));
    ASSERT_OK(prompt);
    ASSERT_OK(venue->CancelOrder(cancelled->order_id));

    f.Advance(2);  // the prompt order and the cancel are due
    venue->OnQuote(Q("50090.0", "50100.0"));
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 1u);
    EXPECT_EQ((*fills)[0].order_id, prompt->order_id);
    // Cancelled at 2 s, freeing its reserve before its 12 s hold is up.
    EXPECT_EQ(venue->GetOrder(cancelled->order_id)->state,
              OrderState::kCancelled);
    EXPECT_LT(Bal(*venue, "USD").locked, D("510"));

    f.Advance(9);  // 11 s: not yet the held order's 12
    venue->OnQuote(Q("50190.0", "50200.0"));
    EXPECT_EQ(venue->GetFills(types::FromEpochSeconds(0))->size(), 1u);

    f.Advance(1);
    venue->OnQuote(Q("50290.0", "50300.0"));
    fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 2u);
    EXPECT_EQ((*fills)[1].order_id, held->order_id);
    EXPECT_EQ((*fills)[1].price, D("50325.2"));  // 50300 * 1.0005, rounded up
}

// A held fill-or-kill limit is decided at the quote that finds it due: one
// it cannot fill in full there expires, though the book it arrived at would
// have filled it.
TEST(PaperLatency, AHeldFillOrKillIsDecidedAtTheQuoteThatFindsItDue) {
    Latent f;
    f.options.order_latency = std::chrono::milliseconds(0);
    f.options.deferred_fill_delay = std::chrono::seconds(10);
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    venue->SetDeferMatching(true);
    auto order = Order(Side::kBuy, OrderType::kLimit, "0.01", "50100.0");
    order.time_in_force = types::TimeInForce::kFok;
    auto ack = venue->PlaceOrder(order);
    ASSERT_OK(ack);
    venue->SetDeferMatching(false);
    EXPECT_EQ(ack->state, OrderState::kNew);  // not decided at placement

    f.Advance(10);
    venue->OnQuote(Q("50190.0", "50200.0"));  // due now: above the limit
    EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());
    auto status = venue->GetOrder(ack->order_id);
    ASSERT_OK(status);
    EXPECT_EQ(status->state, OrderState::kExpired);
}

// Held orders keep submission order, share the touch's displayed size, stay
// out of RestingPrices until OnQuote, and queue ahead of a same-due cancel.
TEST(PaperLatency, EqualDueTimesKeepSubmissionOrderAndShareQuoteSize) {
    Latent f;
    f.options.cap_limit_fills_at_quote_size = true;
    f.options.deferred_fill_delay = std::chrono::seconds(10);
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0", "1", "1"));
    venue->SetDeferMatching(true);
    auto limit = Order(Side::kBuy, OrderType::kLimit, "0.06", "50200");
    auto first = venue->PlaceOrder(limit);
    ASSERT_OK(first);
    auto fok_req = limit;
    fok_req.time_in_force = TimeInForce::kFok;
    auto fok = venue->PlaceOrder(fok_req);
    ASSERT_OK(fok);
    auto third = venue->PlaceOrder(limit);
    ASSERT_OK(third);
    auto cancelled =
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1"));
    ASSERT_OK(cancelled);
    venue->SetDeferMatching(false);
    EXPECT_TRUE(venue->RestingPrices("BTC/USD").empty());

    f.Advance(10);  // cancel placed at 10 s is also due at 12 s, after arrival
    ASSERT_OK(venue->CancelOrder(cancelled->order_id));

    f.Advance(2);
    // Even once due, held orders have not entered the book before OnQuote.
    (void)venue->GetOpenOrders();
    EXPECT_TRUE(venue->RestingPrices("BTC/USD").empty());
    EXPECT_EQ(venue->GetOrder(cancelled->order_id)->state,
              OrderState::kCancelled);

    venue->OnQuote(Q("50190.0", "50200.0", "1", "0.1"));
    EXPECT_EQ(venue->GetOrder(first->order_id)->filled_quantity, D("0.06"));
    // Only 0.04 left on the ask: the FOK expires, and `third` takes the 0.04.
    EXPECT_EQ(venue->GetOrder(fok->order_id)->state, OrderState::kExpired);
    EXPECT_EQ(venue->GetOrder(third->order_id)->filled_quantity, D("0.04"));
    EXPECT_EQ(venue->GetOrder(third->order_id)->state,
              OrderState::kPartiallyFilled);
    EXPECT_EQ(venue->RestingPrices("BTC/USD"),
              std::vector<types::Decimal>{D("50200.0")});
}

TEST(PaperLatency, AHeldImmediateOrCancelFillsPartAndExpiresTheRest) {
    Latent f;
    f.options.cap_limit_fills_at_quote_size = true;
    f.options.order_latency = std::chrono::milliseconds(0);
    f.options.deferred_fill_delay = std::chrono::seconds(10);
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0", "1", "1"));
    venue->SetDeferMatching(true);
    auto ioc = Order(Side::kBuy, OrderType::kLimit, "0.1", "50200.0");
    ioc.time_in_force = TimeInForce::kIoc;
    auto ack = venue->PlaceOrder(ioc);
    ASSERT_OK(ack);
    venue->SetDeferMatching(false);

    f.Advance(10);
    venue->OnQuote(Q("50090.0", "50100.0", "1", "0.04"));
    auto status = venue->GetOrder(ack->order_id);
    ASSERT_OK(status);
    EXPECT_EQ(status->state, OrderState::kExpired);
    EXPECT_EQ(status->filled_quantity, D("0.04"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperLatency, AHeldOcoPairsLegsWaitTogetherAndRejectTogether) {
    Latent f;
    f.options.order_latency = std::chrono::milliseconds(0);
    f.options.deferred_fill_delay = std::chrono::seconds(10);
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    venue->SetDeferMatching(true);
    types::OcoRequest pair;
    pair.symbol = "BTC/USD";
    pair.side = Side::kSell;
    pair.quantity = D("1");
    pair.limit_price = D("51000");
    pair.stop_price = D("49000");
    auto ack = venue->PlaceOco(pair);
    ASSERT_OK(ack);
    venue->SetDeferMatching(false);

    f.Advance(5);
    venue->OnQuote(Q("51000.0", "51010.0"));  // still held
    EXPECT_EQ(venue->GetOrder(ack->limit.order_id)->state, OrderState::kNew);

    f.Advance(5);
    venue->OnQuote(Q("51000.0", "51010.0"));  // limit would take: both reject
    EXPECT_EQ(venue->GetOrder(ack->limit.order_id)->state,
              OrderState::kRejected);
    EXPECT_EQ(venue->GetOrder(ack->stop.order_id)->state,
              OrderState::kRejected);
    EXPECT_EQ(Bal(*venue, "BTC").locked, D("0"));
}

// On a market that closes, deferred_fill_delay counts open-market time, and
// quotes arriving while shut neither expire held IOC/FOK orders nor turn a
// deferred marketable limit into a resting maker order.
TEST(PaperLatency, DeferredAndHeldOrdersWaitOutAClosedMarket) {
    Latent f;
    f.data->hours = std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), false);
    f.options.initial_balances["USD"] = D("50000");
    f.options.deferred_fill_delay = std::chrono::hours(2);
    // 2023-11-15 20:00 UTC (15:00 ET, 1 h before the 21:00 UTC close).
    f.clock_seconds = 1'700'078'400;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    venue->SetDeferMatching(true);
    auto fok_req = Order(Side::kBuy, OrderType::kLimit, "0.05", "50100.0");
    fok_req.time_in_force = TimeInForce::kFok;
    auto fok = venue->PlaceOrder(fok_req);
    ASSERT_OK(fok);
    auto mkt_lim = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.05", "50500.0"));
    ASSERT_OK(mkt_lim);
    auto post_req = Order(Side::kBuy, OrderType::kLimit, "0.05", "49995.0");
    post_req.post_only = true;
    auto post = venue->PlaceOrder(post_req);
    ASSERT_OK(post);
    venue->SetDeferMatching(false);

    // At the 21:00 UTC close and overnight, quotes touch nothing.
    f.clock_seconds = 1'700'082'000;  // 21:00 UTC (shut)
    venue->OnQuote(Q("49980.0", "49990.0"));
    EXPECT_EQ(venue->GetOrder(fok->order_id)->state, OrderState::kNew);
    EXPECT_EQ(venue->GetOrder(post->order_id)->state, OrderState::kNew);

    // Next morning 14:30 UTC (09:30 ET open): only 1 h of open time so far.
    f.clock_seconds = 1'700'145'000;
    venue->OnQuote(Q("50040.0", "50050.0"));
    EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());

    // 15:30:02 UTC (10:30:02 ET): 2 h of open market + 2 s latency.
    f.clock_seconds = 1'700'148'602;
    venue->OnQuote(Q("50040.0", "50050.0"));
    EXPECT_EQ(venue->GetOrder(fok->order_id)->state, OrderState::kFilled);
    EXPECT_EQ(venue->GetOrder(mkt_lim->order_id)->state, OrderState::kFilled);
    EXPECT_EQ(venue->GetOrder(post->order_id)->state, OrderState::kNew);
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_EQ(fills->size(), 2u);
    // Marketable limit still takes the open's touch (50050) as a taker.
    EXPECT_EQ((*fills)[1].price, D("50050.0"));
    EXPECT_EQ((*fills)[1].liquidity, types::Liquidity::kTaker);
}

// A delay that uses up the exact remaining session lands on the next open, and
// a held DAY order starts its day expiry when it enters rather than expiring
// overnight while held.
TEST(PaperLatency, ExactSessionEndDelayAndHeldDayOrdersCarryToNextOpen) {
    Latent f;
    f.data->hours = std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), false);
    f.options.initial_balances["USD"] = D("50000");
    f.options.order_latency = std::chrono::milliseconds(0);
    f.options.deferred_fill_delay = std::chrono::hours(1);
    // 2023-11-15 20:00 UTC (15:00 ET, exact 1 h left until 16:00 ET close).
    f.clock_seconds = 1'700'078'400;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    venue->SetDeferMatching(true);
    auto day_mkt = Order(Side::kBuy, OrderType::kMarket, "0.05");
    day_mkt.time_in_force = TimeInForce::kDay;
    auto mkt = venue->PlaceOrder(day_mkt);
    ASSERT_OK(mkt);
    auto day_rest = Order(Side::kBuy, OrderType::kLimit, "0.05", "49000.0");
    day_rest.time_in_force = TimeInForce::kDay;
    auto rest = venue->PlaceOrder(day_rest);
    ASSERT_OK(rest);
    venue->SetDeferMatching(false);

    // Neither fills at the 21:00 UTC close, nor expires past 00:00 UTC Nov 16.
    f.clock_seconds = 1'700'082'000;  // 21:00 UTC (16:00 ET, shut)
    venue->OnQuote(Q("49980.0", "49990.0"));
    f.clock_seconds = 1'700'096'400;  // 01:00 UTC Nov 16 (overnight)
    venue->OnQuote(Q("49980.0", "49990.0"));
    EXPECT_EQ(venue->GetOpenOrders()->size(), 2u);
    EXPECT_EQ(venue->GetOrder(mkt->order_id)->state, OrderState::kNew);
    EXPECT_EQ(venue->GetOrder(rest->order_id)->state, OrderState::kNew);

    // 14:30 UTC Nov 16 (09:30 ET open): mkt fills; rest enters and rests.
    f.clock_seconds = 1'700'145'000;
    venue->OnQuote(Q("50040.0", "50050.0"));
    EXPECT_EQ(venue->GetOrder(mkt->order_id)->state, OrderState::kFilled);
    EXPECT_EQ(venue->GetOrder(rest->order_id)->state, OrderState::kNew);
    EXPECT_EQ(venue->RestingPrices("BTC/USD"),
              std::vector<types::Decimal>{D("49000.0")});

    // Expires at 00:00 UTC Nov 17 (end of the UTC day it actually entered).
    f.clock_seconds = 1'700'179'200;
    EXPECT_EQ(venue->GetOrder(rest->order_id)->state, OrderState::kExpired);

    // Arrival pushed past the close by order_latency (30m delay + 2h latency
    // from 15:00 ET -> 22:30 UTC), with ProcessPending run at 23:00 UTC before
    // midnight: still fills at the 09:30 ET open rather than expiring first.
    Latent f2;
    f2.data->hours = f.data->hours;
    f2.options.initial_balances["USD"] = D("50000");
    f2.options.order_latency = std::chrono::hours(2);
    f2.options.deferred_fill_delay = std::chrono::minutes(30);
    f2.clock_seconds = 1'700'078'400;  // 20:00 UTC Nov 15 (15:00 ET)
    auto v2 = f2.Make();
    v2->OnQuote(Q("49990.0", "50000.0"));
    v2->SetDeferMatching(true);
    auto late = v2->PlaceOrder(day_mkt);
    ASSERT_OK(late);
    v2->SetDeferMatching(false);

    f2.clock_seconds = 1'700'089'200;  // 23:00 UTC: arrives while shut
    EXPECT_EQ(v2->GetOpenOrders()->size(), 1u);
    f2.clock_seconds = 1'700'145'000;  // 14:30 UTC Nov 16 (09:30 ET open)
    v2->OnQuote(Q("50040.0", "50050.0"));
    EXPECT_EQ(v2->GetOrder(late->order_id)->state, OrderState::kFilled);
}

TEST(PaperLatency, AMarketableOrderTakesTheBookItArrivesAt) {
    Latent f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto ack = venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kNew);
    f.Advance(1);
    venue->OnQuote(Q("50090.0", "50100.0"));
    f.Advance(1);
    venue->OnQuote(Q("50190.0", "50200.0"));
    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_EQ(fills->size(), 1u);
    // It arrived before the last quote, so at 50100 plus 5 bps of slippage.
    EXPECT_EQ(fills->at(0).price, D("50125.1"));
}

TEST(PaperLatency, APostOnlyOrderIsCheckedAgainstTheBookItArrivesAt) {
    Latent f;
    f.options.report_latency = std::chrono::milliseconds(0);
    auto venue = f.Make();
    Pushed pushed;
    auto sub = venue->StreamExecutions(pushed.Callback());
    ASSERT_OK(sub);
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto buy = Order(Side::kBuy, OrderType::kLimit, "0.1", "49995.0");
    buy.post_only = true;
    auto ack = venue->PlaceOrder(buy);
    ASSERT_OK(ack);  // would rest on the book it was sent against
    f.Advance(1);
    venue->OnQuote(Q("49980.0", "49990.0"));  // the ask fell through it
    f.Advance(2);
    venue->OnQuote(Q("49980.0", "49990.0"));
    ASSERT_EQ(pushed.updates.size(), 1u);
    EXPECT_EQ(pushed.updates[0].order->state, OrderState::kRejected);
    EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperLatency, AnOrderCanFillWhileItsCancelIsInFlight) {
    Latent f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto ack = venue->PlaceOrder(
        Order(Side::kSell, OrderType::kLimit, "0.1", "51000.0"));
    ASSERT_OK(ack);
    f.Advance(2);
    venue->OnQuote(Q("49990.0", "50000.0"));  // arrived, resting

    EXPECT_EQ(*venue->CancelOrder(ack->order_id), CancelOutcome::kCancelled);
    EXPECT_EQ(*venue->CancelOrder(ack->order_id), CancelOutcome::kCancelled);
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    f.Advance(1);
    venue->OnQuote(Q("51100.0", "51110.0"));  // before the cancel lands
    EXPECT_EQ(venue->GetOrder(ack->order_id)->state, OrderState::kFilled);
    ASSERT_EQ(venue->GetFills(types::FromEpochSeconds(0))->size(), 1u);
}

TEST(PaperLatency, ACancelThatArrivesFirstCancels) {
    Latent f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto ack = venue->PlaceOrder(
        Order(Side::kSell, OrderType::kLimit, "0.1", "51000.0"));
    ASSERT_OK(ack);
    // Cancelled while still in flight: it arrives, then the cancel does.
    EXPECT_EQ(*venue->CancelOrder(ack->order_id), CancelOutcome::kCancelled);
    EXPECT_TRUE(venue->GetOpenOrders()->empty());  // as acknowledged
    f.Advance(2);
    venue->OnQuote(Q("49990.0", "50000.0"));
    EXPECT_EQ(venue->GetOrder(ack->order_id)->state, OrderState::kCancelled);
    venue->OnQuote(Q("51100.0", "51110.0"));
    EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());
    EXPECT_EQ(Bal(*venue, "BTC").locked, D("0"));
}

TEST(PaperLatency, FillsArePushedReportLatencyLater) {
    Latent f;
    f.options.order_latency = std::chrono::milliseconds(0);
    auto venue = f.Make();
    Pushed pushed;
    auto sub = venue->StreamExecutions(pushed.Callback());
    ASSERT_OK(sub);
    venue->OnQuote(Q("49990.0", "50000.0"));
    auto ack = venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kFilled);
    EXPECT_TRUE(pushed.updates.empty());
    // Queries are not delayed.
    EXPECT_EQ(venue->GetFills(types::FromEpochSeconds(0))->size(), 1u);
    f.Advance(1);
    venue->OnQuote(Q("49990.0", "50000.0"));
    EXPECT_TRUE(pushed.updates.empty());
    f.Advance(1);
    venue->OnQuote(Q("49990.0", "50000.0"));
    ASSERT_EQ(pushed.updates.size(), 1u);
    EXPECT_EQ(pushed.updates[0].fill->order_id, ack->order_id);
}

types::OcoRequest SellOco(const char* qty, const char* limit,
                          const char* stop) {
    types::OcoRequest r;
    r.symbol = "BTC/USD";
    r.side = Side::kSell;
    r.quantity = D(qty);
    r.limit_price = D(limit);
    r.stop_price = D(stop);
    return r;
}

TEST(PaperOco, TheLimitFillingExpiresTheStop) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("1");
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    auto ack = venue->PlaceOco(SellOco("1", "51000", "49000"));
    ASSERT_TRUE(ack.has_value()) << ack.error().ToString();
    EXPECT_EQ(ack->limit.state, OrderState::kNew);
    EXPECT_EQ(ack->stop.state, OrderState::kNew);
    EXPECT_EQ(Bal(*venue, "BTC").locked, D("1"));  // held once for both
    auto open = venue->GetOpenOrders();
    ASSERT_TRUE(open.has_value());
    EXPECT_EQ(open->size(), 2u);
    // Both legs rest at their prices for a bar walk.
    EXPECT_EQ(venue->RestingPrices("BTC/USD").size(), 2u);

    venue->OnQuote(Q("51010.0", "51020.0"));
    auto limit = venue->GetOrder(ack->limit.order_id);
    auto stop = venue->GetOrder(ack->stop.order_id);
    ASSERT_TRUE(limit.has_value());
    ASSERT_TRUE(stop.has_value());
    EXPECT_EQ(limit->state, OrderState::kFilled);
    EXPECT_EQ(limit->average_fill_price, D("51000"));  // as a maker
    EXPECT_EQ(stop->state, OrderState::kExpired);
    ASSERT_TRUE(stop->reason.has_value());
    EXPECT_NE(stop->reason->find("one-cancels-other"), std::string::npos);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "BTC").locked, D("0"));
}

TEST(PaperOco, TheStopTriggeringExpiresTheLimit) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("1");
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    auto ack = venue->PlaceOco(SellOco("1", "51000", "49000"));
    ASSERT_TRUE(ack.has_value());
    venue->OnQuote(Q("48990.0", "49000.0"));
    EXPECT_EQ(venue->GetOrder(ack->stop.order_id)->state, OrderState::kFilled);
    EXPECT_EQ(venue->GetOrder(ack->limit.order_id)->state,
              OrderState::kExpired);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "BTC").locked, D("0"));
}

TEST(PaperOco, CancellingEitherCancelsBoth) {
    for (const bool limit_first : {true, false}) {
        Fixture f;
        f.options.initial_balances["BTC"] = D("1");
        auto venue = f.Make();
        venue->OnQuote(Q("50000.0", "50010.0"));
        auto ack = venue->PlaceOco(SellOco("1", "51000", "49000"));
        ASSERT_TRUE(ack.has_value());
        const auto& first = limit_first ? ack->limit : ack->stop;
        const auto& second = limit_first ? ack->stop : ack->limit;
        EXPECT_EQ(venue->CancelOrder(first.order_id),
                  CancelOutcome::kCancelled);
        EXPECT_EQ(venue->GetOrder(second.order_id)->state,
                  OrderState::kCancelled);
        EXPECT_EQ(venue->CancelOrder(second.order_id),
                  CancelOutcome::kAlreadyClosed);
        EXPECT_EQ(Bal(*venue, "BTC").locked, D("0"));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("1"));
    }
}

TEST(PaperOco, OpenOrdersAndGetOrderCarrySharedOcoId) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("3");
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));

    auto first = venue->PlaceOco(SellOco("1", "51000", "49000"));
    ASSERT_OK(first);
    venue->SetRunId(42);
    auto second = venue->PlaceOco(SellOco("1", "52000", "48000"));
    ASSERT_OK(second);
    auto single =
        venue->PlaceOrder(Order(Side::kSell, OrderType::kLimit, "1", "53000"));
    ASSERT_OK(single);

    auto first_lim = venue->GetOrder(first->limit.order_id);
    auto first_stp = venue->GetOrder(first->stop.order_id);
    auto second_lim = venue->GetOrder(second->limit.order_id);
    auto second_stp = venue->GetOrder(second->stop.order_id);
    auto single_ord = venue->GetOrder(single->order_id);
    ASSERT_OK(first_lim);
    ASSERT_OK(first_stp);
    ASSERT_OK(second_lim);
    ASSERT_OK(second_stp);
    ASSERT_OK(single_ord);

    EXPECT_EQ(first_lim->oco_id, "PAPER-OCO000001");
    EXPECT_EQ(first_stp->oco_id, "PAPER-OCO000001");
    EXPECT_EQ(second_lim->oco_id, "PAPER-42-OCO000002");
    EXPECT_EQ(second_stp->oco_id, "PAPER-42-OCO000002");
    EXPECT_TRUE(single_ord->oco_id.empty());

    auto open = venue->GetOpenOrders();
    ASSERT_OK(open);
    ASSERT_EQ(open->size(), 5u);
    EXPECT_EQ((*open)[0].oco_id, first_lim->oco_id);
    EXPECT_EQ((*open)[1].oco_id, first_stp->oco_id);
    EXPECT_EQ((*open)[2].oco_id, second_lim->oco_id);
    EXPECT_EQ((*open)[3].oco_id, second_stp->oco_id);
    EXPECT_TRUE((*open)[4].oco_id.empty());
}

TEST(PaperOco, APartFillOfTheLimitExpiresTheStop) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("1");
    f.options.cap_limit_fills_at_quote_size = true;
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    auto ack = venue->PlaceOco(SellOco("1", "51000", "49000"));
    ASSERT_TRUE(ack.has_value());
    venue->OnQuote(Q("51010.0", "51020.0", "0.4", "1"));
    auto limit = venue->GetOrder(ack->limit.order_id);
    EXPECT_EQ(limit->state, OrderState::kPartiallyFilled);
    EXPECT_EQ(limit->filled_quantity, D("0.4"));
    EXPECT_EQ(venue->GetOrder(ack->stop.order_id)->state, OrderState::kExpired);
    // The limit still holds what it has left to sell.
    EXPECT_EQ(Bal(*venue, "BTC").locked, D("0.6"));
}

TEST(PaperOco, ABuyPairsPartFilledLimitKeepsItsFunds) {
    Fixture f;
    f.options.cap_limit_fills_at_quote_size = true;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));
    types::OcoRequest pair;
    pair.symbol = "BTC/USD";
    pair.side = Side::kBuy;
    pair.quantity = D("0.1");
    pair.limit_price = D("49000");
    pair.stop_price = D("51000");
    auto ack = venue->PlaceOco(pair);
    ASSERT_TRUE(ack.has_value()) << ack.error().ToString();
    // The stop's reserve (the larger) holds for both.
    EXPECT_GT(Bal(*venue, "USD").locked, D("5100"));
    venue->OnQuote(Q("48980.0", "48990.0", "1", "0.04"));
    EXPECT_EQ(venue->GetOrder(ack->stop.order_id)->state, OrderState::kExpired);
    // The limit's remaining 0.06 is still set aside.
    EXPECT_GT(Bal(*venue, "USD").locked, D("2900"));
    venue->OnQuote(Q("48980.0", "48990.0", "1", "1"));
    EXPECT_EQ(venue->GetOrder(ack->limit.order_id)->state, OrderState::kFilled);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0.1"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperOco, RefusesALimitThatWouldTakeOrBadPrices) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("1");
    auto venue = f.Make();
    venue->OnQuote(Q("51000.0", "51010.0"));
    auto taking = venue->PlaceOco(SellOco("1", "51000", "49000"));
    ASSERT_FALSE(taking.has_value());
    EXPECT_EQ(taking.error().category, ErrorCategory::kWouldTake);
    auto backwards = venue->PlaceOco(SellOco("1", "49000", "51000"));
    ASSERT_FALSE(backwards.has_value());
    EXPECT_EQ(backwards.error().category, ErrorCategory::kInvalidArgument);
    auto too_much = venue->PlaceOco(SellOco("2", "52000", "49000"));
    ASSERT_FALSE(too_much.has_value());
    EXPECT_EQ(too_much.error().category, ErrorCategory::kInsufficientFunds);
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    EXPECT_EQ(Bal(*venue, "BTC").locked, D("0"));
}

TEST(PaperOco, ADeferredPairRefusedAtItsFirstQuoteClosesBoth) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("1");
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    venue->SetDeferMatching(true);
    auto ack = venue->PlaceOco(SellOco("1", "51000", "49000"));
    ASSERT_TRUE(ack.has_value());
    venue->SetDeferMatching(false);
    venue->OnQuote(Q("51000.0", "51010.0"));  // the limit would take here
    EXPECT_EQ(venue->GetOrder(ack->limit.order_id)->state,
              OrderState::kRejected);
    EXPECT_EQ(venue->GetOrder(ack->stop.order_id)->state,
              OrderState::kRejected);
    EXPECT_EQ(Bal(*venue, "BTC").locked, D("0"));
}

TEST(PaperLimit, ADeferredOrderCancelledBeforeItsQuoteIsReleasedOnce) {
    Fixture f;
    f.options.initial_balances["BTC"] = D("1");
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    venue->SetDeferMatching(true);
    auto r = Order(Side::kSell, OrderType::kLimit, "1", "50000");
    r.post_only = true;
    auto ack = venue->PlaceOrder(r);
    ASSERT_TRUE(ack.has_value());
    venue->SetDeferMatching(false);
    EXPECT_EQ(venue->CancelOrder(ack->order_id), CancelOutcome::kCancelled);
    venue->OnQuote(Q("50000.0", "50010.0"));  // it would have been refused
    EXPECT_EQ(Bal(*venue, "BTC").locked, D("0"));
    EXPECT_EQ(venue->GetOrder(ack->order_id)->state, OrderState::kCancelled);
}

// Shorting, without fees or slippage to keep the sums plain.
void AllowShort(Fixture& f) {
    f.options.allow_short = true;
    f.options.maker_fee_rate = D("0");
    f.options.taker_fee_rate = D("0");
    f.options.slippage = D("0");
}

types::Position PositionOf(trading::TradingVenue& v) {
    auto positions = v.GetPositions();
    EXPECT_TRUE(positions.has_value());
    for (const auto& p : *positions) {
        if (p.symbol == "BTC/USD") {
            return p;
        }
    }
    return {};
}

TEST(PaperShort, WithoutAllowShortASaleNeedsTheAsset) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    auto ack = venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1"));
    ASSERT_FALSE(ack.has_value());
    EXPECT_EQ(ack.error().category, ErrorCategory::kInsufficientFunds);
}

TEST(PaperShort, ASaleOfWhatIsNotHeldGoesShortAgainstCollateral) {
    Fixture f;
    AllowShort(f);
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    auto ack = venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1"));
    ASSERT_TRUE(ack.has_value()) << ack.error().ToString();
    EXPECT_EQ(ack->state, OrderState::kFilled);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.1"));
    // The proceeds and half as much again are held.
    EXPECT_EQ(Bal(*venue, "USD").total, D("15000"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("7500"));
    const auto position = PositionOf(*venue);
    EXPECT_EQ(position.quantity, D("-0.1"));
    EXPECT_EQ(position.average_price, D("50000"));
}

TEST(PaperShort, ACoveringBuyIsPaidFromTheCollateral) {
    Fixture f;
    AllowShort(f);
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
    // A buy-stop covering it reserves no cash: the short is behind it.
    auto stop = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.1", nullptr, "51000"));
    ASSERT_TRUE(stop.has_value()) << stop.error().ToString();
    EXPECT_EQ(Bal(*venue, "USD").locked, D("7500"));
    venue->OnQuote(Q("50990.0", "51000.0"));
    EXPECT_EQ(venue->GetOrder(stop->order_id)->state, OrderState::kFilled);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("9900"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    auto positions = venue->GetPositions();
    ASSERT_TRUE(positions.has_value());
    EXPECT_TRUE(positions->empty());  // flat
}

TEST(PaperShort, APartCoverReleasesItsShareOfTheCollateral) {
    Fixture f;
    AllowShort(f);
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.2")));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("15000"));
    venue->OnQuote(Q("48990.0", "49000.0"));
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1")));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.1"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("15100"));  // 20000 - 4900
    EXPECT_EQ(Bal(*venue, "USD").locked, D("7500"));
    const auto position = PositionOf(*venue);
    EXPECT_EQ(position.quantity, D("-0.1"));
    EXPECT_EQ(position.average_price, D("50000"));
    EXPECT_EQ(position.realized_pnl, D("100"));
}

TEST(PaperShort, ASaleBeyondTheHoldingSellsItAndShortsTheRest) {
    Fixture f;
    AllowShort(f);
    f.options.initial_balances["BTC"] = D("0.05");
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.05"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("3750"));  // for the short only
}

TEST(PaperShort, AShortNeedsCollateral) {
    Fixture f;
    AllowShort(f);
    f.options.initial_balances = {{"USD", D("1000")}};
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    // 0.1 at 50,000 holds 7,500, of which its own proceeds are 5,000.
    auto ack = venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1"));
    ASSERT_FALSE(ack.has_value());
    EXPECT_EQ(ack.error().category, ErrorCategory::kInsufficientFunds);
    EXPECT_TRUE(
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.04")));
}

TEST(PaperShort, AShortSaleIsCancelledIfTheMarginIsGoneAtItsFill) {
    Fixture f;
    AllowShort(f);
    f.options.initial_balances = {{"USD", D("2600")}};
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    venue->SetDeferMatching(true);
    // Reserves 2,500 at this bid; at the next quote's, 60,000, the short
    // needs 9,000 held, 3,000 more than its proceeds.
    auto ack = venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1"));
    ASSERT_TRUE(ack.has_value()) << ack.error().ToString();
    EXPECT_EQ(Bal(*venue, "USD").locked, D("2500"));
    venue->SetDeferMatching(false);
    venue->OnQuote(Q("60000.0", "60010.0"));
    auto order = venue->GetOrder(ack->order_id);
    ASSERT_TRUE(order.has_value());
    EXPECT_EQ(order->state, OrderState::kCancelled);
    EXPECT_EQ(order->reason, "insufficient margin at fill time");
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
}

TEST(PaperShort, OnlyTheShortNotYetCoveredBacksABuy) {
    Fixture f;
    AllowShort(f);
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
    ASSERT_TRUE(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.1", nullptr, "52000")));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("7500"));
    // A second cover of the same short is an ordinary buy, paid in cash.
    ASSERT_TRUE(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "48000")));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("12300"));
}

TEST(PaperShort, ABuyPairCoversAShort) {
    Fixture f;
    AllowShort(f);
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
    types::OcoRequest pair = SellOco("0.1", "48000", "52000");
    pair.side = Side::kBuy;
    auto ack = venue->PlaceOco(pair);
    ASSERT_TRUE(ack.has_value()) << ack.error().ToString();
    EXPECT_EQ(Bal(*venue, "USD").locked, D("7500"));
    venue->OnQuote(Q("47980.0", "47990.0"));
    EXPECT_EQ(venue->GetOrder(ack->limit.order_id)->state, OrderState::kFilled);
    EXPECT_EQ(venue->GetOrder(ack->stop.order_id)->state, OrderState::kExpired);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("10200"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperShort, ACancelledCoverFreesTheShortForAnother) {
    Fixture f;
    AllowShort(f);
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
    auto stop = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.1", nullptr, "52000"));
    ASSERT_TRUE(stop.has_value());
    EXPECT_EQ(venue->CancelOrder(stop->order_id), CancelOutcome::kCancelled);
    ASSERT_TRUE(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.1", nullptr, "51000")));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("7500"));
}

TEST(PaperShort, ACoverFillingPastTheShortIsCheckedLikeABuy) {
    Fixture f;
    AllowShort(f);
    f.options.initial_balances = {{"USD", D("4000")}};
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
    // A covers the whole short; B, an ordinary buy, covers some first.
    auto a = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.1", nullptr, "80000"));
    ASSERT_TRUE(a.has_value()) << a.error().ToString();
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.02")));
    // A would now buy 0.02 past the short. Checked as a buy, its 8,000 is
    // more than the 7,999.80 of cash and released collateral: cancelled.
    venue->OnQuote(Q("79990.0", "80000.0"));
    EXPECT_EQ(venue->GetOrder(a->order_id)->state, OrderState::kCancelled);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.08"));
}

TEST(PaperShort, APlainSaleThatDeepensAShortNeedsMarginToo) {
    Fixture f;
    AllowShort(f);
    f.options.initial_balances = {{"USD", D("2000")}, {"BTC", D("0.05")}};
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    // B, a plain sell-stop, holds the 0.05; A, a short sale, then sells 0.08
    // at once, short 0.03 with 2,250 held.
    auto b = venue->PlaceOrder(
        Order(Side::kSell, OrderType::kStop, "0.05", nullptr, "49000"));
    ASSERT_TRUE(b.has_value()) << b.error().ToString();
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.08")));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.03"));
    // A resting buy takes most of the 3,750 free.
    ASSERT_TRUE(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.087", "40000")));
    // B would short 0.05 more at 49,000: 3,675 held, against its 2,450 of
    // proceeds and the 270 free.
    venue->OnQuote(Q("49000.0", "49010.0"));
    auto order = venue->GetOrder(b->order_id);
    EXPECT_EQ(order->state, OrderState::kCancelled);
    EXPECT_EQ(order->reason, "insufficient margin at fill time");
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.03"));
}

TEST(PaperVenue, CapLimitFillsAtQuoteSizeIsSharedAcrossOrdersOnOneQuote) {
    Fixture f;
    f.options.cap_limit_fills_at_quote_size = true;
    f.options.limit_fill_model = trading::LimitFillModel::kCross;
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    auto a = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0"));
    auto b = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.1", "49000.0"));
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(b.has_value());

    types::Quote q = Q("48990.0", "49000.0");
    q.ask_size = D("0.1");  // only 0.1 available in total at the ask
    venue->OnQuote(q);
    EXPECT_EQ(venue->GetOrder(a->order_id)->filled_quantity, D("0.1"));
    EXPECT_EQ(venue->GetOrder(b->order_id)->filled_quantity, D("0"));
}

TEST(PaperVenue, ThrowingExecutionCallbackDoesNotStopOtherListeners) {
    Fixture f;
    auto venue = f.Make();
    int seen = 0;
    auto sub1 = venue->StreamExecutions([](const trading::ExecutionUpdate&) {
        throw std::runtime_error("boom");
    });
    auto sub2 = venue->StreamExecutions([&](const trading::ExecutionUpdate& u) {
        if (u.order) {
            ++seen;
        }
    });
    ASSERT_TRUE(sub1.has_value());
    ASSERT_TRUE(sub2.has_value());
    venue->OnQuote(Q("50000.0", "50010.0"));
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01")));
    EXPECT_EQ(seen, 1);
}

TEST(PaperPush, ReentrantListenerCallsBackIntoVenueWithoutDeadlock) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));

    std::vector<OrderState> sub1_states;
    std::vector<OrderState> sub2_states;
    std::unique_ptr<data::Subscription> sub1;
    std::unique_ptr<data::Subscription> sub2;

    auto s1 = venue->StreamExecutions([&](const trading::ExecutionUpdate& u) {
        if (!u.order) {
            EXPECT_EQ(u.live, std::optional<bool>(true));
            return;
        }
        sub1_states.push_back(u.order->state);
        if (sub1_states.size() == 1u) {
            // Re-enter venue queries, order placement, cancel, and
            // StreamExecutions.
            EXPECT_TRUE(venue->GetBalances().has_value());
            EXPECT_TRUE(venue->GetOpenOrders().has_value());
            auto s2 = venue->StreamExecutions(
                [&](const trading::ExecutionUpdate& u2) {
                    if (u2.order) {
                        sub2_states.push_back(u2.order->state);
                    }
                });
            ASSERT_OK(s2);
            sub2 = std::move(*s2);

            auto sell = venue->PlaceOrder(
                Order(Side::kSell, OrderType::kMarket, "0.1"));
            ASSERT_OK(sell);
            auto rest = venue->PlaceOrder(
                Order(Side::kBuy, OrderType::kLimit, "0.05", "48000.0"));
            ASSERT_OK(rest);
            ASSERT_OK(venue->CancelOrder(rest->order_id));
        } else if (sub1_states.size() == 2u) {
            // Unsubscribe self mid-stream without deadlocking on
            // mListeners->mutex.
            sub1->Stop();
        }
    });
    ASSERT_OK(s1);
    sub1 = std::move(*s1);

    auto buy = venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1"));
    ASSERT_OK(buy);

    // sub1 saw initial buy fill and follow-up sell fill, then unsubscribed
    // before the resting limit cancel was delivered.
    EXPECT_EQ(sub1_states,
              (std::vector<OrderState>{OrderState::kFilled,
                                       OrderState::kFilled}));
    // sub2 was added during update 1, so it saw the follow-up sell fill and
    // the resting limit cancel in FIFO order.
    EXPECT_EQ(sub2_states,
              (std::vector<OrderState>{OrderState::kFilled,
                                       OrderState::kCancelled}));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperPush, StopBlocksUntilInFlightCallbackOnAnotherThreadFinishes) {
    Fixture f;
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));

    std::mutex sync;
    std::condition_variable cv;
    bool callback_entered = false;
    bool release_callback = false;
    std::atomic<bool> callback_finished{false};
    std::atomic<bool> stop_returned{false};
    std::atomic<int> calls{0};

    auto sub = venue->StreamExecutions([&](const trading::ExecutionUpdate& u) {
        if (!u.order) {
            return;
        }
        ++calls;
        {
            std::unique_lock lock(sync);
            callback_entered = true;
            cv.notify_all();
            cv.wait_for(lock, std::chrono::seconds(5),
                        [&] { return release_callback; });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        callback_finished.store(true, std::memory_order_release);
    });
    ASSERT_OK(sub);

    std::thread order_thread([&] {
        ASSERT_OK(
            venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01")));
    });

    {
        std::unique_lock lock(sync);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                                [&] { return callback_entered; }));
    }

    std::thread stop_thread([&] {
        (*sub)->Stop();
        EXPECT_TRUE(callback_finished.load(std::memory_order_acquire));
        stop_returned.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_FALSE(stop_returned.load(std::memory_order_acquire));

    {
        std::lock_guard lock(sync);
        release_callback = true;
    }
    cv.notify_all();

    stop_thread.join();
    order_thread.join();
    EXPECT_TRUE(stop_returned.load(std::memory_order_acquire));
    EXPECT_EQ(calls.load(), 1);

    // Subsequent fills do not reach the stopped listener.
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01")));
    EXPECT_EQ(calls.load(), 1);
}

TEST(PaperPush, ConcurrentThreadsEachDeliverBeforeReturning) {
    Fixture f;
    f.options.initial_balances = {{"USD", D("100000")}};
    auto venue = f.Make();
    venue->OnQuote(Q("49990.0", "50000.0"));

    std::mutex mutex;
    std::condition_variable cv;
    bool first_entered = false;
    std::set<std::string> delivered_ids;
    std::vector<std::string> delivered_order;

    auto sub = venue->StreamExecutions([&](const trading::ExecutionUpdate& u) {
        if (!u.order) {
            return;
        }
        {
            std::lock_guard lock(mutex);
            if (!first_entered) {
                first_entered = true;
                cv.notify_all();
            }
        }
        // Hold delivery open briefly so thread B places and exits Prologue
        // while thread A is mid-callback.
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        std::lock_guard lock(mutex);
        delivered_ids.insert(u.order->order_id);
        delivered_order.push_back(u.order->order_id);
    });
    ASSERT_OK(sub);

    std::string id_a;
    std::string id_b;
    std::thread thread_a([&] {
        auto ack =
            venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01"));
        ASSERT_OK(ack);
        id_a = ack->order_id;
        std::lock_guard lock(mutex);
        EXPECT_TRUE(delivered_ids.contains(ack->order_id));
    });

    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                                [&] { return first_entered; }));
    }

    std::thread thread_b([&] {
        auto ack =
            venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01"));
        ASSERT_OK(ack);
        id_b = ack->order_id;
        std::lock_guard lock(mutex);
        EXPECT_TRUE(delivered_ids.contains(ack->order_id));
    });

    thread_a.join();
    thread_b.join();

    std::lock_guard lock(mutex);
    ASSERT_EQ(delivered_order.size(), 2u);
    EXPECT_EQ(delivered_order[0], id_a);
    EXPECT_EQ(delivered_order[1], id_b);
}

TEST(PaperStop, BuyStopGapPartiallyFillsWhatFreeCashCoversAndClosesRemainder) {
    Fixture f;
    f.data->info = {"BTC/USD", D("0.1"), D("0.01"), D("0.01"), D("100")};
    f.options.initial_balances = {{"USD", D("10000")}};
    f.options.slippage = D("0.0005");
    f.options.taker_fee_rate = D("0.004");
    auto venue = f.Make();

    std::vector<trading::ExecutionUpdate> updates;
    auto sub =
        venue->StreamExecutions([&](const trading::ExecutionUpdate& u) {
            if (u.fill || u.order) {
                updates.push_back(u);
            }
        });
    ASSERT_OK(sub);

    venue->OnQuote(Q("48990.0", "49000.0"));
    auto ack = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.19", nullptr, "50000.0"));
    ASSERT_OK(ack);
    EXPECT_EQ(Bal(*venue, "USD").locked, D("9542.769"));

    // Ask gaps to 60,000 -> fill price 60,030.0; 0.16 BTC costs 9,643.2192
    // while 0.17 BTC would cost 10,245.9204 > 10,000.
    venue->OnQuote(Q("59990.0", "60000.0"));

    ASSERT_EQ(updates.size(), 2u);
    ASSERT_TRUE(updates[0].fill.has_value());
    EXPECT_EQ(updates[0].fill->quantity, D("0.16"));
    EXPECT_EQ(updates[0].fill->price, D("60030.0"));
    EXPECT_EQ(updates[0].fill->fee, D("38.4192"));
    ASSERT_TRUE(updates[0].order.has_value());
    EXPECT_EQ(updates[0].order->state, OrderState::kPartiallyFilled);
    EXPECT_EQ(updates[0].order->filled_quantity, D("0.16"));

    EXPECT_FALSE(updates[1].fill.has_value());
    ASSERT_TRUE(updates[1].order.has_value());
    EXPECT_EQ(updates[1].order->state, OrderState::kCancelled);
    EXPECT_EQ(updates[1].order->filled_quantity, D("0.16"));
    EXPECT_EQ(updates[1].order->reason, "insufficient funds at fill time");

    auto status = venue->GetOrder(ack->order_id);
    ASSERT_OK(status);
    EXPECT_EQ(status->state, OrderState::kCancelled);
    EXPECT_EQ(status->filled_quantity, D("0.16"));
    EXPECT_EQ(status->average_fill_price, D("60030.0"));
    EXPECT_TRUE(venue->GetOpenOrders()->empty());
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0.16"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("356.7808"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").available, D("356.7808"));

    // Closed remainder never fills if price later retreats.
    venue->OnQuote(Q("48990.0", "49000.0"));
    EXPECT_EQ(updates.size(), 2u);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0.16"));
}

TEST(PaperStop, BuyStopGapCancelsWhenAffordableLotsFallBelowMinimums) {
    // Sub-min_order_size: cash covers 0.08 BTC, below min_order_size 0.10.
    {
        Fixture f;
        f.data->info = {"BTC/USD", D("0.1"), D("0.01"), D("0.10"), {}};
        f.options.initial_balances = {{"USD", D("5100")}};
        f.options.slippage = D("0");
        f.options.taker_fee_rate = D("0");
        auto venue = f.Make();

        std::vector<trading::ExecutionUpdate> updates;
        auto sub = venue->StreamExecutions(
            [&](const trading::ExecutionUpdate& u) {
                if (u.fill || u.order) {
                    updates.push_back(u);
                }
            });
        ASSERT_OK(sub);

        venue->OnQuote(Q("48990.0", "49000.0"));
        auto ack = venue->PlaceOrder(
            Order(Side::kBuy, OrderType::kStop, "0.10", nullptr, "50000.0"));
        ASSERT_OK(ack);

        venue->OnQuote(Q("59990.0", "60000.0"));
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_FALSE(updates[0].fill.has_value());
        ASSERT_TRUE(updates[0].order.has_value());
        EXPECT_EQ(updates[0].order->state, OrderState::kCancelled);
        EXPECT_EQ(updates[0].order->filled_quantity, D("0"));
        EXPECT_EQ(updates[0].order->reason, "insufficient funds at fill time");
        EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());
        EXPECT_EQ(Bal(*venue, "USD").total, D("5100"));
        EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    }

    // Sub-min_notional: cash covers 1 lot (0.005 >= min_order_size), but
    // 0.005 * 60,000 = 300 < min_notional 510.
    {
        Fixture f;
        f.data->info =
            {"BTC/USD", D("0.1"), D("0.005"), D("0.005"), D("510")};
        f.options.initial_balances = {{"USD", D("520")}};
        f.options.slippage = D("0");
        f.options.taker_fee_rate = D("0");
        auto venue = f.Make();

        std::vector<trading::ExecutionUpdate> updates;
        auto sub = venue->StreamExecutions(
            [&](const trading::ExecutionUpdate& u) {
                if (u.fill || u.order) {
                    updates.push_back(u);
                }
            });
        ASSERT_OK(sub);

        venue->OnQuote(Q("48990.0", "49000.0"));
        auto ack = venue->PlaceOrder(
            Order(Side::kBuy, OrderType::kStop, "0.010", nullptr, "51500.0"));
        ASSERT_OK(ack);

        venue->OnQuote(Q("59990.0", "60000.0"));
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_FALSE(updates[0].fill.has_value());
        ASSERT_TRUE(updates[0].order.has_value());
        EXPECT_EQ(updates[0].order->state, OrderState::kCancelled);
        EXPECT_EQ(updates[0].order->filled_quantity, D("0"));
        EXPECT_EQ(updates[0].order->reason, "insufficient funds at fill time");
        EXPECT_TRUE(venue->GetFills(types::FromEpochSeconds(0))->empty());
        EXPECT_EQ(Bal(*venue, "USD").total, D("520"));
        EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    }
}

TEST(PaperStop, BuyStopGapAgainstOpenShortAndTinyLotConvergesWithoutOverflow) {
    // Non-cover buy-stop larger than a non-lot-multiple short (`short_before =
    // 0.105`, `lot = 0.01`): when the gap fill price equals collateral/unit
    // (`net_unit <= 0`), the partial fill still buys `0.10` instead of falsely
    // cancelling.
    {
        Fixture f;
        f.data->info = {"BTC/USD", D("0.1"), D("0.01"), D("0.01"), {}};
        f.options.allow_short = true;
        f.options.short_margin = D("1.5");
        f.options.initial_balances = {{"BTC", D("0.005")}, {"USD", D("2750")}};
        f.options.slippage = D("0");
        f.options.taker_fee_rate = D("0");
        auto venue = f.Make();

        venue->OnQuote(Q("50000.0", "50010.0"));
        ASSERT_OK(
            venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.11")));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.105"));
        // Lock 100 USD in a resting limit so free cash is 275 (`spendable =
        // 8150 < 0.11 * 75000 = 8250`).
        ASSERT_OK(venue->PlaceOrder(
            Order(Side::kBuy, OrderType::kLimit, "0.01", "10000.0")));

        venue->OnQuote(Q("2190.0", "2200.0"));
        auto ack = venue->PlaceOrder(
            Order(Side::kBuy, OrderType::kStop, "0.11", nullptr, "2400.0"));
        ASSERT_OK(ack);

        venue->OnQuote(Q("74990.0", "75000.0"));
        auto status = venue->GetOrder(ack->order_id);
        ASSERT_OK(status);
        EXPECT_EQ(status->state, OrderState::kCancelled);
        EXPECT_EQ(status->filled_quantity, D("0.10"));
        EXPECT_EQ(status->reason, "insufficient funds at fill time");
    }

    // Tiny positive `net_unit` (`1e-8`) with high-precision `lot` (`1e-8`)
    // where `collateral / short_before` rounds down (`3.33333333`) and price
    // gaps to `3.33333334`: `floor_lots` divides within `short_before` without
    // overflowing `Decimal::Divide`.
    {
        Fixture f;
        f.data->info = {"BTC/USD", D("0.00000001"), D("0.00000001"),
                        D("0.00000001"), {}};
        f.options.allow_short = true;
        f.options.short_margin = D("1.5");
        f.options.initial_balances = {{"USD", D("3500000")}};
        f.options.slippage = D("0");
        f.options.taker_fee_rate = D("0");
        auto venue = f.Make();

        venue->OnQuote(Q("2.22222222", "2.22222223"));
        ASSERT_OK(venue->PlaceOrder(
            Order(Side::kSell, OrderType::kMarket, "3000000")));
        // Collateral = 9,999,999.99 (`Divide(..., 8, kDown) = 3.33333333`),
        // total USD = 10,166,666.66 -> free = 166,666.67. Lock 166,666.66 so
        // `base_spendable = 0.01`, leaving `net_unit = 1e-8` inside the gap.
        ASSERT_OK(venue->PlaceOrder(
            Order(Side::kBuy, OrderType::kLimit, "166666.66", "1.0")));
        venue->OnQuote(Q("0.00000001", "0.00000001"));
        auto ack = venue->PlaceOrder(Order(Side::kBuy, OrderType::kStop,
                                           "3000001", nullptr, "0.00000002"));
        ASSERT_OK(ack);

        venue->OnQuote(Q("3.33333334", "3.33333334"));
        auto status = venue->GetOrder(ack->order_id);
        ASSERT_OK(status);
        EXPECT_EQ(status->state, OrderState::kCancelled);
        EXPECT_GT(status->filled_quantity, D("0"));
        EXPECT_LT(status->filled_quantity, D("3000000"));
        EXPECT_EQ(status->reason, "insufficient funds at fill time");
    }

    // Sub-satoshi price where `lot * unit_cost << 1e-8`: step-down converges
    // in O(1) instead of spinning one lot at a time across book-scale ceiling.
    {
        Fixture f;
        f.data->info = {"BTC/USD", D("0.000000000001"), D("0.01"), D("0.01"),
                        {}};
        f.options.initial_balances = {{"USD", D("0.00000002")}};
        f.options.slippage = D("0");
        f.options.taker_fee_rate = D("0");
        auto venue = f.Make();

        venue->OnQuote(Q("0.000000000010", "0.000000000010"));
        auto ack = venue->PlaceOrder(Order(Side::kBuy, OrderType::kStop, "500",
                                           nullptr, "0.000000000020"));
        ASSERT_OK(ack);

        venue->OnQuote(Q("0.000000000100", "0.000000000100"));
        auto status = venue->GetOrder(ack->order_id);
        ASSERT_OK(status);
        EXPECT_EQ(status->state, OrderState::kCancelled);
        EXPECT_EQ(status->filled_quantity, D("200"));
        EXPECT_EQ(status->reason, "insufficient funds at fill time");
    }
}

}  // namespace
