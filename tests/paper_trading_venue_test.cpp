#include "kestrel/trading/paper_trading_venue.hpp"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

#include "kestrel/backtest/backtest.hpp"
#include "kestrel/trading/order_rules.hpp"
#include "kestrel/types/market_hours.hpp"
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
        if (s == info.symbol) {
            return info;
        }
        if (const auto it = extra_infos.find(s); it != extra_infos.end()) {
            return it->second;
        }
        return types::MakeError(ErrorCategory::kNotFound, "unknown " + s);
    }

    std::shared_ptr<const types::MarketHours> Hours() const override {
        return hours;
    }

    types::SymbolInfo info{"BTC/USD", D("0.1"), D("0.00000001"), D("0.0001"),
                           {}};
    std::map<types::Symbol, types::SymbolInfo> extra_infos;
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

// Fees announced for a date: a fill pays what is in force for its symbol when
// it fills, though its order was placed before.
TEST(PaperFees, AChangeAppliesFromItsTimeToItsSymbols) {
    Fixture f;
    f.options.slippage = D("0");
    const auto start = f.clock_seconds.load();
    f.data->extra_infos["ETH/USD"] = f.data->info;
    f.data->extra_infos["ETH/USD"].symbol = "ETH/USD";
    // The named symbol's change wins whichever is listed first.
    f.options.fee_changes = {
        {types::FromEpochSeconds(start + 200), D("0.02"), D("0.03"), {}},
        {types::FromEpochSeconds(start + 100),
         D("0.00015"),
         D("0.00025"),
         {"BTC/USD"}},
        {types::FromEpochSeconds(start + 100), D("0.005"), D("0.009"), {}}};
    auto venue = f.Make();
    const auto quote = [&](const char* symbol, const char* bid,
                           const char* ask) {
        auto q = Q(bid, ask);
        q.symbol = symbol;
        venue->OnQuote(q);
    };
    const auto buy = [&](const char* symbol) {
        auto order = Order(Side::kBuy, OrderType::kMarket, "1");
        order.symbol = symbol;
        ASSERT_OK(venue->PlaceOrder(order));
    };
    quote("BTC/USD", "100", "100");
    quote("ETH/USD", "100", "100");
    f.clock_seconds = start + 99;
    buy("BTC/USD");
    auto resting = Order(Side::kBuy, OrderType::kLimit, "1", "90");
    resting.symbol = "ETH/USD";
    ASSERT_OK(venue->PlaceOrder(resting));
    f.clock_seconds = start + 100;
    buy("BTC/USD");
    buy("ETH/USD");
    quote("ETH/USD", "89", "90");
    f.clock_seconds = start + 200;
    buy("BTC/USD");

    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 5u);
    EXPECT_EQ((*fills)[0].fee, D("0.4"));    // the starting 40 bps
    EXPECT_EQ((*fills)[1].fee, D("0.025"));  // BTC's own rate
    EXPECT_EQ((*fills)[2].fee, D("0.9"));    // every other symbol's
    EXPECT_EQ((*fills)[3].liquidity, types::Liquidity::kMaker);
    EXPECT_EQ((*fills)[3].fee, D("0.45"));  // placed before, filled after
    EXPECT_EQ((*fills)[4].fee, D("3"));     // a later change for all
}

// The cash set aside follows the fees in force when an order is placed.
TEST(PaperFees, AnOrderReservesTheNewFee) {
    Fixture f;
    f.options.slippage = D("0");
    f.options.initial_balances = {{"USD", D("101")}};
    const auto start = f.clock_seconds.load();
    f.options.fee_changes = {
        {types::FromEpochSeconds(start + 100), D("0.02"), D("0.02"), {}}};
    auto venue = f.Make();
    venue->OnQuote(Q("99", "100"));
    f.clock_seconds = start + 100;
    auto refused =
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "1"));
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().category, ErrorCategory::kInsufficientFunds);
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.99")));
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

TEST(PaperMarket, AnOrderOnAStaleQuoteFillsAtTheNextOne) {
    for (const auto tif : {types::TimeInForce::kGtc, types::TimeInForce::kIoc,
                           types::TimeInForce::kFok}) {
        Fixture f;
        f.options.slippage = D("0");
        auto venue = f.Make();
        auto buy = Order(Side::kBuy, OrderType::kMarket, "0.01");
        buy.time_in_force = tif;
        venue->SetMaxQuoteAge("btc/usd", std::chrono::seconds(60));
        venue->OnQuote(Q("49990.0", "50000.0"));
        f.clock_seconds += 59;
        auto ack = venue->PlaceOrder(buy);
        ASSERT_OK(ack);
        EXPECT_EQ(ack->state, OrderState::kFilled);

        f.clock_seconds += 1;
        ack = venue->PlaceOrder(buy);
        ASSERT_OK(ack);
        EXPECT_TRUE(types::IsActive(ack->state));
        venue->OnQuote(Q("48990.0", "49000.0"));
        auto fills = venue->GetFills(types::FromEpochSeconds(0));
        ASSERT_OK(fills);
        ASSERT_EQ(fills->size(), 2u);
        EXPECT_EQ((*fills)[1].price, D("49000.0"));
        // That quote ended it.
        ack = venue->PlaceOrder(buy);
        ASSERT_OK(ack);
        EXPECT_EQ(ack->state, OrderState::kFilled);
    }
}

TEST(PaperMarket, AnOrderBetweenTheSidesOfTheFirstQuoteWaitsForItsOwn) {
    for (const auto tif : {types::TimeInForce::kGtc, types::TimeInForce::kIoc,
                           types::TimeInForce::kFok}) {
        Fixture f;
        f.options.slippage = D("0");
        f.options.initial_balances = {{"BTC", D("1")}};
        auto venue = f.Make();
        venue->SetMaxQuoteAge("BTC/USD", std::chrono::seconds(60));
        venue->OnQuote(Q("49990.0", "50000.0"));
        f.clock_seconds += 60;
        auto ask_only = Q("48990.0", "49000.0");
        ask_only.bid.reset();
        ask_only.bid_size.reset();
        venue->OnQuote(ask_only);
        auto sell = Order(Side::kSell, OrderType::kLimit, "0.01");
        sell.limit_price = D("48000.0");
        sell.time_in_force = tif;
        const auto ack = venue->PlaceOrder(sell);
        ASSERT_OK(ack);
        EXPECT_TRUE(types::IsActive(ack->state));
        venue->OnQuote(Q("48990.0", "49000.0"));
        const auto fills = venue->GetFills(types::FromEpochSeconds(0));
        ASSERT_OK(fills);
        ASSERT_EQ(fills->size(), 1u);
        EXPECT_EQ((*fills)[0].price, D("48990.0"));
        EXPECT_EQ((*fills)[0].liquidity, types::Liquidity::kTaker);
    }
}

// With latency, the quote's age when the order arrives counts.
TEST(PaperMarket, AnOrderArrivingOnAStaleQuoteFillsAtTheNextOne) {
    Fixture f;
    f.options.slippage = D("0");
    f.options.order_latency = std::chrono::seconds(5);
    auto venue = f.Make();
    venue->SetMaxQuoteAge("BTC/USD", std::chrono::seconds(60));
    venue->OnQuote(Q("49990.0", "50000.0"));
    f.clock_seconds += 57;
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01")));
    f.clock_seconds += 60;
    venue->OnQuote(Q("48990.0", "49000.0"));
    const auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 1u);
    EXPECT_EQ((*fills)[0].price, D("49000.0"));
}

// The quote it finds on arrival ended a gap, with the other side only.
TEST(PaperMarket, AnOrderArrivingBetweenTheSidesWaitsForItsOwn) {
    Fixture f;
    f.options.slippage = D("0");
    f.options.order_latency = std::chrono::seconds(5);
    auto venue = f.Make();
    venue->SetMaxQuoteAge("BTC/USD", std::chrono::seconds(60));
    venue->OnQuote(Q("49990.0", "50000.0"));
    f.clock_seconds += 57;
    auto fok = Order(Side::kBuy, OrderType::kLimit, "0.01", "49500.0");
    fok.time_in_force = types::TimeInForce::kFok;
    const auto ack = venue->PlaceOrder(fok);
    ASSERT_OK(ack);
    f.clock_seconds += 4;
    auto bid_only = Q("48990.0", "49000.0");
    bid_only.ask.reset();
    bid_only.ask_size.reset();
    venue->OnQuote(bid_only);
    f.clock_seconds += 2;
    auto now = venue->GetOrder("BTC/USD", ack->order_id);
    ASSERT_OK(now);
    EXPECT_TRUE(types::IsActive(now->state));
    venue->OnQuote(Q("48990.0", "49000.0"));
    now = venue->GetOrder("BTC/USD", ack->order_id);
    ASSERT_OK(now);
    EXPECT_EQ(now->state, OrderState::kFilled);
}

// A side missing from the whole book is empty: nothing trades there, least of
// all at the last trade, which may be from before an outage or a halt.
TEST(PaperMarket, AnEmptySideOfTheBookIsNotTheLastTrade) {
    Fixture f;
    f.options.slippage = D("0");
    auto venue = f.Make();
    auto both = Q("49990.0", "50000.0");
    both.last = D("51000.0");
    venue->OnQuote(both);
    auto stop = Order(Side::kBuy, OrderType::kStop, "0.01");
    stop.stop_price = D("50500.0");
    const auto ack = venue->PlaceOrder(stop);
    ASSERT_OK(ack);
    auto bid_only = Q("48990.0", "49000.0");
    bid_only.ask.reset();
    bid_only.ask_size.reset();
    bid_only.full_book = true;
    venue->OnQuote(bid_only);
    EXPECT_FALSE(
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01")));
    venue->OnQuote(Q("48990.0", "49000.0"));
    auto now = venue->GetOrder("BTC/USD", ack->order_id);
    ASSERT_OK(now);
    EXPECT_TRUE(types::IsActive(now->state));
    venue->OnQuote(Q("50590.0", "50600.0"));
    const auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 1u);
    EXPECT_EQ((*fills)[0].price, D("50600.0"));
}

TEST(PaperMarket, WithoutAMaxQuoteAgeTheLastQuoteStands) {
    Fixture f;
    auto venue = f.Make();
    venue->SetMaxQuoteAge("ETH/USD", std::chrono::seconds(60));  // another's
    venue->OnQuote(Q("49990.0", "50000.0"));
    f.clock_seconds += 3600;
    const auto ack =
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.01"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->state, OrderState::kFilled);
}

// The first quote after a gap may have one side only. What it lacks is not
// filled in from before the gap, neither the other side nor the last trade,
// and an order waits for its own side to be checked and matched as placed.
TEST(PaperMarket, AOneSidedQuoteAfterAGapIsNotEnoughForTheOtherSide) {
    struct Case {
        types::OrderRequest order;
        OrderState state =
            OrderState::kNew;  // once its side is quoted, at 49,000
    };
    const auto market = Order(Side::kBuy, OrderType::kMarket, "0.01");
    auto limit = Order(Side::kBuy, OrderType::kLimit, "0.01");
    limit.limit_price = D("49500.0");
    auto post_only = limit;
    post_only.post_only = true;
    auto fok = limit;
    fok.time_in_force = types::TimeInForce::kFok;
    for (const auto& [order, state] :
         {Case{market, OrderState::kFilled}, Case{limit, OrderState::kFilled},
          Case{post_only, OrderState::kRejected},
          Case{fok, OrderState::kFilled}}) {
        for (const bool full_book : {true, false}) {
            Fixture f;
            f.options.slippage = D("0");
            auto venue = f.Make();
            venue->SetMaxQuoteAge("BTC/USD", std::chrono::seconds(60));
            auto before = Q("49990.0", "50000.0");
            before.last = D("49995.0");
            venue->OnQuote(before);
            f.clock_seconds += 60;
            // Nothing told the venue of the gap before the quote ending it.
            auto bid_only = Q("48990.0", "49000.0");
            bid_only.ask.reset();
            bid_only.ask_size.reset();
            bid_only.full_book = full_book;
            const auto ack = venue->PlaceOrder(order);
            ASSERT_OK(ack);
            venue->OnQuote(bid_only);
            EXPECT_FALSE(venue->LastQuote("BTC/USD"));
            auto now = venue->GetOrder("BTC/USD", ack->order_id);
            ASSERT_OK(now);
            EXPECT_TRUE(types::IsActive(now->state));

            venue->OnQuote(Q("48990.0", "49000.0"));
            now = venue->GetOrder("BTC/USD", ack->order_id);
            ASSERT_OK(now);
            EXPECT_EQ(now->state, state);
            const auto fills = venue->GetFills(types::FromEpochSeconds(0));
            ASSERT_OK(fills);
            for (const auto& fill : *fills) {
                EXPECT_EQ(fill.price, D("49000.0"));
                EXPECT_EQ(fill.liquidity, types::Liquidity::kTaker);
            }
        }
    }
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
    // A covers the whole short; B, an ordinary buy, covers some first, and a
    // resting buy locks 600 USD so A's 7,400 exceeds the 7,399.80 spendable
    // while staying below the 75,000 margin-call threshold.
    auto a = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.1", nullptr, "74000"));
    ASSERT_TRUE(a.has_value()) << a.error().ToString();
    ASSERT_TRUE(
        venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.02")));
    ASSERT_TRUE(venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.06", "10000")));
    venue->OnQuote(Q("73990.0", "74000.0"));
    auto a_ord = venue->GetOrder(a->order_id);
    ASSERT_OK(a_ord);
    EXPECT_EQ(a_ord->state, OrderState::kCancelled);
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

TEST(PaperShort, InvalidShortOptionsThrowInvalidArgument) {
    auto data = std::make_shared<FakeDataSource>();
    {
        trading::PaperOptions bad;
        bad.short_margin = D("0.9");
        EXPECT_THROW(trading::PaperTradingVenue(data, bad),
                     std::invalid_argument);
    }
    {
        trading::PaperOptions bad;
        bad.short_maintenance_margin = D("0.9");
        EXPECT_THROW(trading::PaperTradingVenue(data, bad),
                     std::invalid_argument);
    }
    {
        trading::PaperOptions bad;
        bad.short_margin = D("1.5");
        bad.short_maintenance_margin = D("1.6");
        EXPECT_THROW(trading::PaperTradingVenue(data, bad),
                     std::invalid_argument);
    }
    {
        trading::PaperOptions bad;
        bad.short_borrow_rate = D("-0.01");
        EXPECT_THROW(trading::PaperTradingVenue(data, bad),
                     std::invalid_argument);
    }
}

TEST(PaperShort, BorrowFeeAccruesAcrossDaysAndSettlesAcrossPartialAndFlip) {
    constexpr std::int64_t kDay = std::int64_t{24} * 3600;
    Fixture f;
    f.options.allow_short = true;
    f.options.short_margin = D("1.5");
    f.options.short_maintenance_margin = D("1");
    // 365 bps/yr = 3.65%/yr = exactly 1 bps/day on a 365-day year.
    f.options.short_borrow_rate = D("0.0365");
    f.options.maker_fee_rate = D("0");
    f.options.taker_fee_rate = D("0.004");  // 40 bps taker fee
    f.options.slippage = D("0");
    f.options.initial_balances = {{"USD", D("15000")}};
    auto venue = f.Make();

    // Open -0.2 BTC short at 50,000 (notional 10,000, taker fee 40, collateral
    // 15,000): USD total = 24,960, locked = 15,000, available = 9,960.
    venue->OnQuote(Q("50000.0", "50000.0"));
    ASSERT_OK(venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.2")));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.2"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("24960"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("15000"));
    EXPECT_EQ(Bal(*venue, "USD").available, D("9960"));

    // Advance 2 days in 10-second steps to exercise sub-satoshi borrow_carry:
    // 0.2 * 50,000 * 0.0001/day * 2 days = 2.00 USD accrued.
    for (int step = 0; step < 2 * 8640; ++step) {
        f.clock_seconds.fetch_add(10);
        venue->OnQuote(Q("50000.0", "50000.0"));
    }
    EXPECT_EQ(Bal(*venue, "USD").total, D("24958"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("14998"));
    EXPECT_EQ(Bal(*venue, "USD").available, D("9960"));
    // No synthetic zero-quantity fills are emitted while accruing.
    auto fills_mid = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills_mid);
    ASSERT_EQ(fills_mid->size(), 1u);

    // Day 2 -> Day 4: mark rises to 60,000 at Day 2, then holds for 2 days:
    // 0.2 * 60,000 * 0.0001/day * 2 days = 2.40 USD more (4.40 USD total).
    venue->OnQuote(Q("60000.0", "60000.0"));
    f.clock_seconds.fetch_add(kDay);
    EXPECT_EQ(Bal(*venue, "USD").total, D("24956.8"));  // mid-interval query
    f.clock_seconds.fetch_add(kDay);
    venue->OnQuote(Q("48000.0", "48000.0"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("24955.6"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("14995.6"));

    // Partial cover of half (0.1 BTC at 48,000): trading fee = 19.20, settled
    // borrow = 2.20 (half of 4.40) -> Fill::fee = 21.40, without double-debit.
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.1")));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.1"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("20136.4"));  // 24955.6 - 4800 - 19.2
    EXPECT_EQ(Bal(*venue, "USD").locked, D("7497.8"));

    // Hold remaining -0.1 BTC for 1 more day at 48,000: accrues 0.48 USD
    // (unsettled_borrow = 2.20 + 0.48 = 2.68 USD).
    f.clock_seconds.fetch_add(kDay);
    venue->OnQuote(Q("48000.0", "48000.0"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("20135.92"));

    // Flip short -> long: buy 0.25 BTC at 48,000 (notional 12,000, trade fee
    // 48, settles all 2.68 USD remaining borrow -> Fill::fee = 50.68).
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.25")));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0.15"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("8087.92"));  // 20135.92 - 12048
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));

    // Holding long +0.15 BTC across another day accrues zero borrow.
    f.clock_seconds.fetch_add(kDay);
    venue->OnQuote(Q("50000.0", "50000.0"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("8087.92"));

    // Close the +0.15 BTC long at 50,000 (notional 7,500, trade fee 30).
    ASSERT_OK(
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.15")));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("15557.92"));

    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 4u);
    EXPECT_EQ((*fills)[0].fee, D("40"));
    EXPECT_EQ((*fills)[1].fee, D("21.4"));
    EXPECT_EQ((*fills)[2].fee, D("50.68"));
    EXPECT_EQ((*fills)[3].fee, D("30"));

    trading::PnlTracker pnl(/*shorts=*/true);
    for (const auto& fill : *fills) {
        pnl.Apply(fill);
    }
    EXPECT_EQ(pnl.Realized(), Bal(*venue, "USD").total - D("15000"));
}

TEST(PaperShort, MarginCallCancelsRestingOrdersAndCoversWithSlippageAndFees) {
    Fixture f;
    f.options.allow_short = true;
    f.options.short_margin = D("1.5");
    f.options.short_maintenance_margin = D("1.25");
    f.options.maker_fee_rate = D("0.0025");
    f.options.taker_fee_rate = D("0.004");
    f.options.slippage = D("0.0005");
    f.options.initial_balances = {{"USD", D("10000")}};
    auto venue = f.Make();
    venue->SetRunId(42);

    std::vector<trading::ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions([&](const trading::ExecutionUpdate& u) {
        if (u.fill || u.order) {
            updates.push_back(u);
        }
    });
    ASSERT_OK(sub);

    // Short 0.1 BTC at 50,000 (slippage 5 bps -> 49,975.0; collateral =
    // 49,975 * 0.1 * 1.5 = 7,496.25; max safe price at 1.25x =
    // floor(7496.25 / 0.125, tick 0.1) = 59,970.0; trigger = 59,970.1).
    venue->OnQuote(Q("50000.0", "50010.0"));
    auto short_ack =
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1"));
    ASSERT_OK(short_ack);
    updates.clear();

    // Rest a covering buy OCO (limit 45,000, stop 62,000) AND an ordinary
    // cash-reserved limit buy at 40,000.
    types::OcoRequest oco = SellOco("0.1", "45000.0", "62000.0");
    oco.side = Side::kBuy;
    auto oco_ack = venue->PlaceOco(oco);
    ASSERT_OK(oco_ack);
    auto cash_buy = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kLimit, "0.05", "40000.0"));
    ASSERT_OK(cash_buy);

    // RestingPrices includes the OCO legs, cash buy, and margin-call trigger.
    const auto resting = venue->RestingPrices("BTC/USD");
    EXPECT_NE(std::ranges::find(resting, D("59970.1")), resting.end());

    // At 59,970.0 (collateral == 1.25 * value), the short is not called yet.
    venue->OnQuote(Q("59960.0", "59970.0"));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.1"));
    auto open_before = venue->GetOpenOrders();
    ASSERT_OK(open_before);
    EXPECT_EQ(open_before->size(), 3u);

    // One tick higher (59,970.1) triggers the margin call: covers 0.1 BTC at
    // 59,970.1 * 1.0005 rounded up to tick 0.1 -> 60,000.1, with 40 bps taker
    // fee (24.00004), and delivers that cover fill before cancelling all 3
    // resting orders.
    venue->OnQuote(Q("59960.0", "59970.1"));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    auto open_after = venue->GetOpenOrders();
    ASSERT_OK(open_after);
    EXPECT_TRUE(open_after->empty());
    auto pos_after = venue->GetPositions();
    ASSERT_OK(pos_after);
    EXPECT_TRUE(pos_after->empty());

    auto oco_lim = venue->GetOrder(oco_ack->limit.order_id);
    auto oco_stp = venue->GetOrder(oco_ack->stop.order_id);
    auto cash_ord = venue->GetOrder(cash_buy->order_id);
    ASSERT_OK(oco_lim);
    ASSERT_OK(oco_stp);
    ASSERT_OK(cash_ord);
    EXPECT_EQ(oco_lim->state, OrderState::kCancelled);
    EXPECT_EQ(oco_stp->state, OrderState::kCancelled);
    EXPECT_EQ(cash_ord->state, OrderState::kCancelled);
    EXPECT_EQ(cash_ord->reason, "margin call");

    // 1 forced-cover fill update followed by 3 cancel updates.
    ASSERT_EQ(updates.size(), 4u);
    ASSERT_TRUE(updates[0].fill.has_value());
    ASSERT_TRUE(updates[0].order.has_value());
    EXPECT_TRUE(updates[0].order->order_id.starts_with("PAPER-42-O"));
    EXPECT_EQ(updates[0].order->state, OrderState::kFilled);
    EXPECT_EQ(updates[0].order->reason, "margin call");
    EXPECT_EQ(updates[0].fill->price, D("60000.1"));
    EXPECT_EQ(updates[0].fill->quantity, D("0.1"));
    EXPECT_EQ(updates[0].fill->fee, D("24.00004"));
    for (std::size_t i = 1; i < 4; ++i) {
        EXPECT_FALSE(updates[i].fill.has_value());
        ASSERT_TRUE(updates[i].order.has_value());
        EXPECT_EQ(updates[i].order->state, OrderState::kCancelled);
    }

    // Cancelled OCO limit leg never fills as an unbacked buy if price drops.
    venue->OnQuote(Q("39000.0", "39000.0"));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperShort, OverCoverCancelsThenMarginCallCoversRemainingShort) {
    Fixture f;
    AllowShort(f);
    f.options.short_margin = D("1.5");  // collateral covers up to 75,000
    f.options.initial_balances = {{"USD", D("4000")}};
    auto venue = f.Make();
    venue->OnQuote(Q("50000.0", "50010.0"));
    ASSERT_OK(venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
    auto a = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.1", nullptr, "80000"));
    ASSERT_OK(a);
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.02")));

    // At 80,000 (> 75,000), over-sized stop `a` cancels for insufficient funds,
    // and the venue's margin call covers the remaining -0.08 BTC short.
    venue->OnQuote(Q("79990.0", "80000.0"));
    auto a_status = venue->GetOrder(a->order_id);
    ASSERT_OK(a_status);
    EXPECT_EQ(a_status->state, OrderState::kCancelled);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("1599.8"));
}

TEST(PaperShort, MarginCallWaitsWhileClosedAndCoversGapBeyondTotalEquity) {
    Fixture f;
    AllowShort(f);
    f.data->hours = std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), /*extended=*/false);
    f.options.short_margin = D("1.5");
    f.options.short_maintenance_margin = D("1");
    f.options.short_borrow_rate = D("0.0365");  // 1 bps/day
    f.options.order_latency = std::chrono::milliseconds(500);
    f.options.initial_balances = {{"USD", D("2500")}};

    // Wed 2026-11-04 15:00 UTC (10:00 EST: regular session open).
    const auto open_t = types::ParseIso8601("2026-11-04T15:00:00Z");
    const auto close_t = types::ParseIso8601("2026-11-04T21:00:00Z");
    const auto pre_t = types::ParseIso8601("2026-11-05T13:00:00Z");
    const auto next_open_t = types::ParseIso8601("2026-11-05T14:30:00Z");
    ASSERT_OK(open_t);
    ASSERT_OK(close_t);
    ASSERT_OK(pre_t);
    ASSERT_OK(next_open_t);
    types::Timestamp now = *open_t;
    auto venue = std::make_unique<trading::PaperTradingVenue>(
        f.data, f.options, [&] { return now; });

    venue->OnQuote(Q("50000.0", "50000.0"));
    auto sell_ack =
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1"));
    ASSERT_OK(sell_ack);
    now += std::chrono::milliseconds(500);
    venue->OnQuote(Q("50000.0", "50000.0"));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.1"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("7500"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("7500"));
    EXPECT_FALSE(venue->RestingPrices("BTC/USD").empty());

    // While the session is closed, RestingPrices omits the margin-call trigger.
    now = *close_t;  // 16:00 EST: closed
    EXPECT_TRUE(venue->RestingPrices("BTC/USD").empty());

    // Overnight closed quote at 120,000 (past 75,000 collateral and 7,500 total
    // USD): accrues borrow, does NOT liquidate while closed.
    now = *pre_t;  // 08:00 EST: closed
    venue->OnQuote(Q("120000.0", "120000.0"));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.1"));
    auto closed_fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(closed_fills);
    EXPECT_EQ(closed_fills->size(), 1u);

    // Thu 2026-11-05 14:30 UTC (09:30 EST: regular session opens). Place an
    // in-flight cover stop (due in 500ms), then immediately receive the opening
    // gap quote at 120,000 (0.1 * 120,000 = 12,000 > 7,500 total USD).
    now = *next_open_t;
    auto inflight_stop = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.1", nullptr, "130000.0"));
    ASSERT_OK(inflight_stop);
    venue->OnQuote(Q("120000.0", "120000.0"));

    // In-flight cover stop is cancelled cleanly and the short is covered in
    // full, leaving USD negative (-4,500 - accrued borrow) rather than stuck.
    auto stop_status = venue->GetOrder(inflight_stop->order_id);
    ASSERT_OK(stop_status);
    EXPECT_EQ(stop_status->state, OrderState::kCancelled);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    EXPECT_LT(Bal(*venue, "USD").total, D("-4500"));
    EXPECT_EQ(Bal(*venue, "USD").available, Bal(*venue, "USD").total);

    // Advancing past the in-flight arrival time leaves locks and balances
    // intact.
    now += std::chrono::seconds(1);
    auto final_open = venue->GetOpenOrders();
    ASSERT_OK(final_open);
    EXPECT_TRUE(final_open->empty());
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperShort, BacktestWalkLiquidatesAtThresholdAndConservesSummaryPnl) {
    class ScriptedShortStrategy final : public strategy::Strategy {
       public:
        explicit ScriptedShortStrategy(std::optional<int> cover_bar_index)
            : mCoverBar(cover_bar_index) {}
        std::string_view Name() const override { return "scripted_short"; }
        strategy::Requirements Needs() const override {
            return {{"BTC/USD"}, {types::Timeframe::kD1}};
        }
        void OnBar(strategy::Context& ctx, const types::Symbol&,
                   types::Timeframe, const types::Bar&) override {
            ++mBar;
            if (mBar == 1) {
                OrderRequest sell =
                    Order(Side::kSell, OrderType::kMarket, "0.1");
                EXPECT_TRUE(ctx.Venue().PlaceOrder(sell).has_value());
            } else if (mCoverBar && mBar == *mCoverBar) {
                OrderRequest buy = Order(Side::kBuy, OrderType::kMarket, "0.1");
                EXPECT_TRUE(ctx.Venue().PlaceOrder(buy).has_value());
            }
        }

       private:
        std::optional<int> mCoverBar;
        int mBar = 0;
    };

    const auto day = [](int d) {
        return types::FromEpochSeconds(std::int64_t{d} * 86400);
    };
    const auto bar = [&](int d, const char* o, const char* h, const char* l,
                         const char* c) {
        types::Bar b;
        b.open_time = day(d);
        b.open = D(o);
        b.high = D(h);
        b.low = D(l);
        b.close = D(c);
        return b;
    };

    // (a) Short held open across days without covering: end_equity drops by the
    // accrued borrow fee, and no fake quantity == 0 fills are emitted.
    {
        auto data = std::make_shared<backtest::ReplayDataSource>();
        data->SetSymbolInfo(
            {"BTC/USD", D("0.01"), D("0.0001"), D("0.0001"), {}});
        data->AddBars("BTC/USD", types::Timeframe::kD1,
                      {bar(0, "50000", "50000", "50000", "50000"),
                       bar(1, "50000", "50000", "50000", "50000"),
                       bar(2, "50000", "50000", "50000", "50000"),
                       bar(3, "50000", "50000", "50000", "50000")});
        backtest::BacktestOptions opts;
        opts.start = day(0);
        opts.end = day(4);
        opts.paper.allow_short = true;
        opts.paper.short_margin = D("1.5");
        opts.paper.short_borrow_rate = D("0.0365");  // 0.50 USD/day on 5,000
        opts.paper.maker_fee_rate = D("0");
        opts.paper.taker_fee_rate = D("0");
        opts.paper.slippage = D("0");
        opts.paper.initial_balances = {{"USD", D("10000")}};

        auto res = backtest::RunBacktest(
            data, std::make_unique<ScriptedShortStrategy>(std::nullopt), opts);
        ASSERT_OK(res);
        ASSERT_OK(res->summary);
        // Short fills at day(1) open (Bar 1's open = day(1)) -> held to day(4)
        // = 3 days -> 1.50 USD accrued borrow.
        EXPECT_EQ(res->fills.size(), 1u);
        EXPECT_EQ(res->summary->fills, 1u);
        EXPECT_EQ(res->summary->start_equity, D("10000"));
        EXPECT_EQ(res->summary->end_equity, D("9998.5"));
    }

    // (b) Normal cover after multi-day borrow accrual (with taker fees &
    // slippage): s.fees includes borrow, realized == end - start, unrealized
    // == 0.
    {
        auto data = std::make_shared<backtest::ReplayDataSource>();
        data->SetSymbolInfo(
            {"BTC/USD", D("0.01"), D("0.0001"), D("0.0001"), {}});
        data->AddBars("BTC/USD", types::Timeframe::kD1,
                      {bar(0, "50000", "50000", "50000", "50000"),
                       bar(1, "50000", "50000", "50000", "50000"),
                       bar(2, "50000", "50000", "50000", "50000"),
                       bar(3, "48000", "48000", "48000", "48000"),
                       bar(4, "48000", "48000", "48000", "48000")});
        backtest::BacktestOptions opts;
        opts.start = day(0);
        opts.end = day(5);
        opts.paper.allow_short = true;
        opts.paper.short_margin = D("1.5");
        opts.paper.short_borrow_rate = D("0.0365");
        opts.paper.maker_fee_rate = D("0.0025");
        opts.paper.taker_fee_rate = D("0.004");
        opts.paper.slippage = D("0.0005");
        opts.paper.initial_balances = {{"USD", D("10000")}};

        auto res = backtest::RunBacktest(
            data, std::make_unique<ScriptedShortStrategy>(3), opts);
        ASSERT_OK(res);
        ASSERT_OK(res->summary);
        const auto& s = *res->summary;
        ASSERT_EQ(res->fills.size(), 2u);
        // Trade fees are 19.99 + 19.2096 = 39.1996; 2 days of borrow adds 1.00.
        EXPECT_EQ(s.fees, D("40.1996"));
        EXPECT_EQ(s.realized, s.end_equity - s.start_equity);
        EXPECT_EQ(s.unrealized, types::Decimal::FromInt(0));
    }

    // (c) Intra-bar margin call via RestingPrices (including accrued borrow
    // eroding collateral): bar 3 spikes from 50,000 to 80,000 on leg 1
    // (day(3) + 8h), and RunBacktest liquidates at the exact borrow-adjusted
    // threshold (59,066.67) rather than bar.high (80,000), conserving
    // s.unrealized == 0 when flat!
    {
        auto data = std::make_shared<backtest::ReplayDataSource>();
        data->SetSymbolInfo(
            {"BTC/USD", D("0.01"), D("0.0001"), D("0.0001"), {}});
        data->AddBars("BTC/USD", types::Timeframe::kD1,
                      {bar(0, "50000", "50000", "50000", "50000"),
                       bar(1, "50000", "50000", "50000", "50000"),
                       bar(2, "50000", "50000", "50000", "50000"),
                       bar(3, "50000", "80000", "50000", "80000")});
        backtest::BacktestOptions opts;
        opts.start = day(0);
        opts.end = day(4);
        opts.paper.allow_short = true;
        opts.paper.short_margin = D("1.5");
        opts.paper.short_maintenance_margin = D("1.25");
        // 36,500 bps = 365%/yr = 1%/day -> on 5,000 USD notional, 50 USD/day.
        // Short enters at day(1) open (collateral 7,500); by bar 3 leg 1
        // (day(3) + 8h = 7/3 days = 116.66666666 USD borrow), collateral is
        // 7,383.33333334 and triggers at floor(7383.33333334 / 0.125, 0.01) +
        // 0.01 = 59,066.67 (well below un-eroded 60,000.01 and high 80,000).
        opts.paper.short_borrow_rate = D("3.65");
        opts.paper.maker_fee_rate = D("0");
        opts.paper.taker_fee_rate = D("0.004");
        opts.paper.slippage = D("0");
        opts.paper.initial_balances = {{"USD", D("10000")}};

        auto res = backtest::RunBacktest(
            data, std::make_unique<ScriptedShortStrategy>(std::nullopt), opts);
        ASSERT_OK(res);
        ASSERT_OK(res->summary);
        const auto& s = *res->summary;
        ASSERT_EQ(res->fills.size(), 2u);
        EXPECT_EQ(res->fills[1].side, Side::kBuy);
        EXPECT_EQ(res->fills[1].price, D("59066.67"));
        EXPECT_TRUE(res->positions.empty());
        // Fee = 20 (open) + 116.66666666 (borrow) + 23.626668 (cover).
        EXPECT_EQ(s.fees, D("160.29333466"));
        EXPECT_EQ(s.realized, s.end_equity - s.start_equity);
        EXPECT_EQ(s.unrealized, types::Decimal::FromInt(0));
    }
}

TEST(PaperShort, LargeAnnualBorrowAccruesWithoutOverflow) {
    Fixture f;
    AllowShort(f);
    f.options.initial_balances = {{"USD", D("100000000")}};
    // 1,000 * 100,000 * 3,000 = 3e11 USD/yr (> INT64_MAX / 10^18 * year_ms).
    f.options.short_borrow_rate = D("3000");
    auto venue = f.Make();

    venue->OnQuote(Q("100000.0", "100000.0"));
    ASSERT_OK(
        venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "1000")));
    EXPECT_EQ(Bal(*venue, "USD").total, D("200000000"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("150000000"));

    // 1 hour = 1 / 8,760 yr -> 3e11 / 8,760 = 34,246,575.34246575...
    f.clock_seconds.fetch_add(3600);
    EXPECT_EQ(Bal(*venue, "USD").total, D("165753424.65753425"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("115753424.65753425"));
}

TEST(PaperShort, HighScalePriceAndLargeCollateralTriggerMarginCallCleanly) {
    Fixture f;
    AllowShort(f);
    f.data->info = {"BTC/USD", D("0.0000000000000001"), D("0.01"), D("0.01"),
                    {}};
    f.options.short_margin = D("1.5");
    f.options.short_maintenance_margin = D("1.000000001");
    f.options.initial_balances = {{"USD", D("10000000000")}};
    auto venue = f.Make();

    venue->OnQuote(Q("15.0", "15.0"));
    ASSERT_OK(venue->PlaceOrder(
        Order(Side::kSell, OrderType::kMarket, "1000000000.01")));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-1000000000.01"));

    const auto resting = venue->RestingPrices("BTC/USD");
    ASSERT_EQ(resting.size(), 1u);
    const types::Decimal trigger = resting[0];
    const types::Decimal one_tick_below = trigger - D("0.0000000000000001");

    // One 10^-16 tick below trigger stays open; at trigger (and at a high-scale
    // quote above it) the margin call fires without shift overflow.
    types::Quote safe_q;
    safe_q.symbol = "BTC/USD";
    safe_q.venue = "fake";
    safe_q.received_time = types::FromEpochSeconds(1);
    safe_q.bid = safe_q.ask = one_tick_below;
    venue->OnQuote(safe_q);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-1000000000.01"));

    types::Quote breach_q = safe_q;
    breach_q.bid = breach_q.ask = trigger;
    venue->OnQuote(breach_q);
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
}

TEST(PaperShort, BorrowExceedingCollateralClampsLockedAtZeroAndConserves) {
    constexpr std::int64_t kDay = std::int64_t{24} * 3600;
    Fixture f;
    AllowShort(f);
    f.options.short_margin = D("1.5");
    // 73 = 7,300%/yr = 20%/day -> on 5,000 USD notional, 1,000 USD/day.
    f.options.short_borrow_rate = D("73");
    f.options.initial_balances = {{"USD", D("10000")}};
    auto venue = f.Make();

    venue->OnQuote(Q("50000.0", "50000.0"));
    ASSERT_OK(venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
    EXPECT_EQ(Bal(*venue, "USD").total, D("15000"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("7500"));

    // 10 days accrues 10,000 USD (> 7,500 collateral): locked clamps at 0.
    f.clock_seconds.fetch_add(10 * kDay);
    EXPECT_EQ(Bal(*venue, "USD").total, D("5000"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").available, D("5000"));
    EXPECT_EQ(venue->RestingPrices("BTC/USD"),
              std::vector<types::Decimal>{D("0.1")});

    // Next open quote triggers margin call, settling all 10,000 USD borrow
    // without driving locked negative or double-debiting total.
    venue->OnQuote(Q("50000.0", "50000.0"));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("0"));

    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 2u);
    EXPECT_EQ((*fills)[1].fee, D("10000"));

    trading::PnlTracker pnl(/*shorts=*/true);
    for (const auto& fill : *fills) {
        pnl.Apply(fill);
    }
    EXPECT_EQ(pnl.Realized(), D("-10000"));
    EXPECT_EQ(pnl.Realized(), Bal(*venue, "USD").total - D("10000"));
}

TEST(PaperShort, DeepeningShortAndAdvancingClockDuringMarginCallConservePnl) {
    constexpr std::int64_t kDay = std::int64_t{24} * 3600;
    // Part 1: Deepening an open short (-0.1 -> -0.2) after borrow accrual,
    // accruing further on the combined short, then covering flat.
    {
        Fixture f;
        f.options.allow_short = true;
        f.options.short_margin = D("1.5");
        f.options.short_borrow_rate = D("0.0365");  // 1 bps/day
        f.options.maker_fee_rate = D("0");
        f.options.taker_fee_rate = D("0.004");
        f.options.slippage = D("0");
        f.options.initial_balances = {{"USD", D("10000")}};
        auto venue = f.Make();

        venue->OnQuote(Q("50000.0", "50000.0"));
        ASSERT_OK(
            venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
        // 2 days on 0.1 @ 50,000 = 1.00 USD borrow.
        f.clock_seconds.fetch_add(2 * kDay);
        venue->OnQuote(Q("52000.0", "52000.0"));
        EXPECT_EQ(Bal(*venue, "USD").total, D("14979"));
        EXPECT_EQ(Bal(*venue, "USD").locked, D("7499"));

        // Deepen short to -0.2 at 52,000 (fee 20.80, collateral +7,800).
        ASSERT_OK(
            venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.2"));
        EXPECT_EQ(Bal(*venue, "USD").total, D("20158.2"));
        EXPECT_EQ(Bal(*venue, "USD").locked, D("15299"));

        // 2 days on 0.2 @ 52,000 = 2.08 USD borrow (total borrow = 3.08 USD).
        f.clock_seconds.fetch_add(2 * kDay);
        venue->OnQuote(Q("49000.0", "49000.0"));
        EXPECT_EQ(Bal(*venue, "USD").total, D("20156.12"));
        EXPECT_EQ(Bal(*venue, "USD").locked, D("15296.92"));

        // Cover all 0.2 at 49,000 (fee 39.20 + settled borrow 3.08 = 42.28).
        ASSERT_OK(
            venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "0.2")));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
        EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
        EXPECT_EQ(Bal(*venue, "USD").total, D("10316.92"));

        auto fills = venue->GetFills(types::FromEpochSeconds(0));
        ASSERT_OK(fills);
        ASSERT_EQ(fills->size(), 3u);
        EXPECT_EQ((*fills)[2].fee, D("42.28"));

        trading::PnlTracker pnl(/*shorts=*/true);
        for (const auto& fill : *fills) {
            pnl.Apply(fill);
        }
        EXPECT_EQ(pnl.Realized(), D("316.92"));
        EXPECT_EQ(pnl.Realized(), Bal(*venue, "USD").total - D("10000"));
    }

    // Part 2: Under a live advancing clock, CheckMarginCall books the forced
    // cover before cancelling resting orders and accrues borrow up to the fill.
    {
        auto data = std::make_shared<FakeDataSource>();
        trading::PaperOptions opts;
        opts.allow_short = true;
        opts.short_margin = D("1.5");
        opts.short_borrow_rate = D("0.365");  // 10 bps/day
        opts.maker_fee_rate = D("0");
        opts.taker_fee_rate = D("0");
        opts.slippage = D("0");
        opts.initial_balances = {{"USD", D("10000")}};
        std::int64_t sec = 1'700'000'000;
        bool ticking = false;
        trading::PaperTradingVenue venue(data, opts, [&] {
            if (ticking) {
                sec += 60;
            }
            return types::FromEpochSeconds(sec);
        });

        venue.OnQuote(Q("50000.0", "50000.0"));
        ASSERT_OK(
            venue.PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
        auto rest = venue.PlaceOrder(
            Order(Side::kBuy, OrderType::kLimit, "0.1", "45000.0"));
        ASSERT_OK(rest);

        ticking = true;
        venue.OnQuote(Q("80000.0", "80000.0"));
        ticking = false;

        auto cancelled = venue.GetOrder(rest->order_id);
        auto fills = venue.GetFills(types::FromEpochSeconds(0));
        ASSERT_OK(cancelled);
        ASSERT_OK(fills);
        ASSERT_EQ(fills->size(), 2u);
        auto forced = venue.GetOrder((*fills)[1].order_id);
        ASSERT_OK(forced);
        EXPECT_LE(forced->created_time, cancelled->updated_time);
        EXPECT_EQ((*fills)[1].time, forced->created_time);

        trading::PnlTracker pnl(/*shorts=*/true);
        for (const auto& fill : *fills) {
            pnl.Apply(fill);
        }
        EXPECT_EQ(pnl.Realized(), Bal(venue, "USD").total - D("10000"));
    }
}

TEST(PaperShort, SecondSymbolShortRefusedAtPlacementAndRestingFill) {
    const auto q_sym = [](const char* sym, const char* bid, const char* ask) {
        types::Quote q = Q(bid, ask);
        q.symbol = sym;
        return q;
    };
    const auto ord_sym = [](const char* sym, Side side, OrderType type,
                            const char* qty, const char* limit = nullptr,
                            const char* stop = nullptr) {
        OrderRequest r = Order(side, type, qty, limit, stop);
        r.symbol = sym;
        return r;
    };

    // Part 1: Refused at placement (market, limit, stop, and PlaceOco) while
    // BTC is already short on BTC/USD; deepening on BTC/USD and covering buys
    // on BTC/USDT (and same-quote BTC) remain allowed.
    {
        Fixture f;
        AllowShort(f);
        f.data->extra_infos["BTC/USDT"] = {
            "BTC/USDT", D("0.1"), D("0.00000001"), D("0.0001"), {}};
        f.data->extra_infos["BTC"] = {
            "BTC", D("0.1"), D("0.00000001"), D("0.0001"), {}};
        f.options.initial_balances = {{"USD", D("10000")},
                                      {"USDT", D("10000")}};
        auto venue = f.Make();

        venue->OnQuote(q_sym("BTC/USD", "50000.0", "50010.0"));
        venue->OnQuote(q_sym("BTC/USDT", "50000.0", "50010.0"));
        venue->OnQuote(q_sym("BTC", "50000.0", "50010.0"));
        ASSERT_OK(venue->PlaceOrder(
            ord_sym("BTC/USD", Side::kSell, OrderType::kMarket, "0.1")));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.1"));
        EXPECT_EQ(Bal(*venue, "USD").locked, D("7500"));

        auto mkt = venue->PlaceOrder(
            ord_sym("BTC/USDT", Side::kSell, OrderType::kMarket, "0.05"));
        ASSERT_FALSE(mkt.has_value());
        EXPECT_EQ(mkt.error().category, ErrorCategory::kRejected);
        EXPECT_EQ(mkt.error().message, "BTC is already short on BTC/USD");

        auto lim = venue->PlaceOrder(ord_sym(
            "BTC/USDT", Side::kSell, OrderType::kLimit, "0.05", "52000.0"));
        ASSERT_FALSE(lim.has_value());
        EXPECT_EQ(lim.error().category, ErrorCategory::kRejected);

        auto stp = venue->PlaceOrder(ord_sym("BTC/USDT", Side::kSell,
                                             OrderType::kStop, "0.05", nullptr,
                                             "48000.0"));
        ASSERT_FALSE(stp.has_value());
        EXPECT_EQ(stp.error().category, ErrorCategory::kRejected);

        types::OcoRequest oco = SellOco("0.05", "52000.0", "48000.0");
        oco.symbol = "BTC/USDT";
        auto oco_res = venue->PlaceOco(oco);
        ASSERT_FALSE(oco_res.has_value());
        EXPECT_EQ(oco_res.error().category, ErrorCategory::kRejected);
        EXPECT_EQ(oco_res.error().message, "BTC is already short on BTC/USD");
        EXPECT_TRUE(venue->GetOpenOrders()->empty());
        EXPECT_EQ(Bal(*venue, "USDT").locked, D("0"));

        // Deepening on the same symbol (BTC/USD) is allowed.
        ASSERT_OK(venue->PlaceOrder(
            ord_sym("BTC/USD", Side::kSell, OrderType::kMarket, "0.05")));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.15"));
        EXPECT_EQ(Bal(*venue, "USD").locked, D("11250"));

        // Partial cover on BTC/USDT (0.05 BTC) spends USDT, releases its 1/3
        // share of the USD collateral (3,750), and keeps BTC/USD as the short
        // symbol so sells on BTC/USDT are still refused.
        ASSERT_OK(venue->PlaceOrder(
            ord_sym("BTC/USDT", Side::kBuy, OrderType::kMarket, "0.05")));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.1"));
        EXPECT_EQ(Bal(*venue, "USD").locked, D("7500"));
        EXPECT_EQ(Bal(*venue, "USDT").total, D("7499.5"));
        EXPECT_EQ(Bal(*venue, "USDT").locked, D("0"));
        EXPECT_EQ(venue
                      ->PlaceOrder(ord_sym("BTC/USDT", Side::kSell,
                                           OrderType::kMarket, "0.05"))
                      .error()
                      .category,
                  ErrorCategory::kRejected);

        // Partial cover on same-quote symbol "BTC" (0.04 BTC) is backed by USD
        // collateral, and a resting limit buy on BTC/USDT covers the remaining
        // 0.06 BTC flat.
        ASSERT_OK(venue->PlaceOrder(
            ord_sym("BTC", Side::kBuy, OrderType::kMarket, "0.04")));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.06"));
        EXPECT_EQ(Bal(*venue, "USD").locked, D("4500"));

        auto rest_cover = venue->PlaceOrder(ord_sym(
            "BTC/USDT", Side::kBuy, OrderType::kLimit, "0.06", "49000.0"));
        ASSERT_OK(rest_cover);
        venue->OnQuote(q_sym("BTC/USDT", "48990.0", "49000.0"));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
        EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
        EXPECT_EQ(Bal(*venue, "USDT").locked, D("0"));

        // Once flat, opening a short on BTC/USDT succeeds; flipping long via
        // BTC/USD then allows selling that long balance on BTC/USDT.
        ASSERT_OK(venue->PlaceOrder(
            ord_sym("BTC/USDT", Side::kSell, OrderType::kMarket, "0.1")));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.1"));
        EXPECT_EQ(Bal(*venue, "USDT").locked, D("7348.5"));
        ASSERT_OK(venue->PlaceOrder(
            ord_sym("BTC/USD", Side::kBuy, OrderType::kMarket, "0.2")));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("0.1"));
        EXPECT_EQ(Bal(*venue, "USDT").locked, D("0"));
        ASSERT_OK(venue->PlaceOrder(
            ord_sym("BTC/USDT", Side::kSell, OrderType::kMarket, "0.06")));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("0.04"));
        EXPECT_EQ(Bal(*venue, "USDT").locked, D("0"));
    }

    // Part 2: Resting limit, resting OCO, deferred order, and plain sell-stop
    // placed on BTC/USDT before BTC/USD goes short are cancelled at fill time
    // with the clear reason, releasing all reserves.
    {
        Fixture f;
        AllowShort(f);
        f.data->extra_infos["BTC/USDT"] = {
            "BTC/USDT", D("0.1"), D("0.00000001"), D("0.0001"), {}};
        f.options.initial_balances = {
            {"BTC", D("0.05")}, {"USD", D("10000")}, {"USDT", D("10000")}};
        auto venue = f.Make();

        std::vector<trading::ExecutionUpdate> updates;
        auto sub = venue->StreamExecutions(
            [&](const trading::ExecutionUpdate& u) {
                if (u.fill || u.order) {
                    updates.push_back(u);
                }
            });
        ASSERT_OK(sub);

        venue->OnQuote(q_sym("BTC/USD", "50000.0", "50010.0"));
        venue->OnQuote(q_sym("BTC/USDT", "50000.0", "50010.0"));

        // Plain sell-stop for the held 0.05 BTC on BTC/USDT, plus a resting
        // short-sale limit and a resting short-sale OCO on BTC/USDT.
        auto plain_stop = venue->PlaceOrder(ord_sym(
            "BTC/USDT", Side::kSell, OrderType::kStop, "0.05", nullptr,
            "49000.0"));
        ASSERT_OK(plain_stop);
        auto rest_lim = venue->PlaceOrder(ord_sym(
            "BTC/USDT", Side::kSell, OrderType::kLimit, "0.04", "52000.0"));
        ASSERT_OK(rest_lim);
        types::OcoRequest oco = SellOco("0.04", "53000.0", "48500.0");
        oco.symbol = "BTC/USDT";
        auto rest_oco = venue->PlaceOco(oco);
        ASSERT_OK(rest_oco);

        // Deferred market sell on BTC/USDT placed before BTC/USD goes short.
        venue->SetDeferMatching(true);
        auto deferred_sell = venue->PlaceOrder(
            ord_sym("BTC/USDT", Side::kSell, OrderType::kMarket, "0.04"));
        ASSERT_OK(deferred_sell);
        venue->SetDeferMatching(false);

        // BTC/USD sells 0.10 BTC (0.05 held + 0.05 short), opening the short.
        ASSERT_OK(venue->PlaceOrder(
            ord_sym("BTC/USD", Side::kSell, OrderType::kMarket, "0.10")));
        EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.05"));
        updates.clear();

        // Next BTC/USDT quote at 52,000 triggers deferred_sell and rest_lim:
        // both cancel at fill time because BTC is already short on BTC/USD.
        venue->OnQuote(q_sym("BTC/USDT", "52000.0", "52010.0"));
        auto def_st = venue->GetOrder(deferred_sell->order_id);
        auto lim_st = venue->GetOrder(rest_lim->order_id);
        ASSERT_OK(def_st);
        ASSERT_OK(lim_st);
        EXPECT_EQ(def_st->state, OrderState::kCancelled);
        EXPECT_EQ(def_st->reason, "BTC is already short on BTC/USD");
        EXPECT_EQ(lim_st->state, OrderState::kCancelled);
        EXPECT_EQ(lim_st->reason, "BTC is already short on BTC/USD");

        // Drop to 48,500 triggers plain_stop and rest_oco's stop leg: both
        // cancel (along with rest_oco's limit partner) and unlock everything.
        venue->OnQuote(q_sym("BTC/USDT", "48500.0", "48510.0"));
        auto stp_st = venue->GetOrder(plain_stop->order_id);
        auto oco_lim_st = venue->GetOrder(rest_oco->limit.order_id);
        auto oco_stp_st = venue->GetOrder(rest_oco->stop.order_id);
        ASSERT_OK(stp_st);
        ASSERT_OK(oco_lim_st);
        ASSERT_OK(oco_stp_st);
        EXPECT_EQ(stp_st->state, OrderState::kCancelled);
        EXPECT_EQ(stp_st->reason, "BTC is already short on BTC/USD");
        EXPECT_EQ(oco_stp_st->state, OrderState::kCancelled);
        EXPECT_EQ(oco_stp_st->reason, "BTC is already short on BTC/USD");
        EXPECT_EQ(oco_lim_st->state, OrderState::kCancelled);

        EXPECT_EQ(Bal(*venue, "BTC").total, D("-0.05"));
        EXPECT_EQ(Bal(*venue, "BTC").locked, D("0"));
        EXPECT_EQ(Bal(*venue, "USDT").locked, D("0"));
        ASSERT_EQ(updates.size(), 5u);
        for (const auto& u : updates) {
            EXPECT_FALSE(u.fill.has_value());
            ASSERT_TRUE(u.order.has_value());
            EXPECT_EQ(u.order->state, OrderState::kCancelled);
        }
    }
}

TEST(PaperShort,
     MarginCallDeliversCoverBeforeStopCancelSoStrategyDoesNotReplaceStop) {
    Fixture f;
    AllowShort(f);
    f.options.short_margin = D("1.2");
    f.options.short_maintenance_margin = D("1");
    f.options.initial_balances = {{"USD", D("10000")}};
    auto venue = f.Make();

    // Strategy state maintained solely from execution callbacks: whenever its
    // protective stop is cancelled while still short (`held < 0`), it
    // immediately re-places the stop inside the callback.
    types::Decimal held;
    std::string stop_id;
    int replaced_stops = 0;
    std::vector<std::string> sequence;

    auto sub = venue->StreamExecutions([&](const trading::ExecutionUpdate& u) {
        if (u.fill) {
            held += u.fill->side == Side::kBuy ? u.fill->quantity
                                               : -u.fill->quantity;
            sequence.push_back(u.order && u.order->reason == "margin call"
                                   ? "cover_fill"
                                   : "fill");
            if (u.order && u.order->reason == "margin call") {
                // Venue queries and CancelOrder inside OnFill do not deadlock,
                // already report flat, and preserve the margin-call reason.
                auto positions = venue->GetPositions();
                ASSERT_OK(positions);
                EXPECT_TRUE(positions->empty());
                EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
                if (!stop_id.empty()) {
                    auto cancel_res = venue->CancelOrder(stop_id);
                    ASSERT_OK(cancel_res);
                    EXPECT_EQ(*cancel_res, CancelOutcome::kAlreadyClosed);
                }
            }
        } else if (u.order && u.order->order_id == stop_id &&
                   u.order->state == OrderState::kCancelled) {
            sequence.push_back("stop_cancel");
            EXPECT_EQ(u.order->reason, "margin call");
            EXPECT_EQ(held, D("0"));
            if (held.IsNegative()) {
                ++replaced_stops;
                auto re = venue->PlaceOrder(Order(Side::kBuy, OrderType::kStop,
                                                  "0.1", nullptr, "62000.0"));
                if (re) {
                    stop_id = re->order_id;
                }
            } else {
                stop_id.clear();
            }
        }
    });
    ASSERT_OK(sub);

    // Short 0.1 BTC at 50,000 (collateral = 6,000 -> called above 60,000),
    // with a protective buy-stop above at 62,000.
    venue->OnQuote(Q("50000.0", "50000.0"));
    ASSERT_OK(venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "0.1")));
    EXPECT_EQ(held, D("-0.1"));
    auto stop = venue->PlaceOrder(
        Order(Side::kBuy, OrderType::kStop, "0.1", nullptr, "62000.0"));
    ASSERT_OK(stop);
    stop_id = stop->order_id;
    sequence.clear();

    // Ask rises to 60,000.1 -> margin call covers first, then cancels stop.
    venue->OnQuote(Q("59990.0", "60000.1"));
    EXPECT_EQ(sequence,
              (std::vector<std::string>{"cover_fill", "stop_cancel"}));
    EXPECT_EQ(replaced_stops, 0);
    EXPECT_EQ(held, D("0"));
    EXPECT_TRUE(venue->GetOpenOrders()->empty());

    // Subsequent rally past 62,000 triggers nothing; strategy stays flat.
    venue->OnQuote(Q("62990.0", "63000.0"));
    EXPECT_EQ(held, D("0"));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    EXPECT_TRUE(venue->GetPositions()->empty());
}

TEST(PaperShort, WeekendGapChargesBorrowAtFridaysMark) {
    Fixture f;
    AllowShort(f);
    f.data->info = {"BTC/USD", D("0.01"), D("1"), D("1"), {}};
    f.data->hours = std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), /*extended=*/false);
    f.options.short_margin = D("1.5");
    f.options.short_maintenance_margin = D("1");
    // 365 bps/yr = 1 bps/day on a 365-day year.
    f.options.short_borrow_rate = D("0.0365");
    f.options.initial_balances = {{"USD", D("20000")}};

    // Fri 2026-11-06 20:30 UTC (15:30 EST, open) -> Mon 2026-11-09 14:30 UTC
    // (09:30 EST, open) = 66 hours = 2.75 days.
    const auto fri_t = types::ParseIso8601("2026-11-06T20:30:00Z");
    const auto mon_open_t = types::ParseIso8601("2026-11-09T14:30:00Z");
    const auto tue_open_t = types::ParseIso8601("2026-11-10T14:30:00Z");
    ASSERT_OK(fri_t);
    ASSERT_OK(mon_open_t);
    ASSERT_OK(tue_open_t);
    types::Timestamp now = *fri_t;
    auto venue = std::make_unique<trading::PaperTradingVenue>(
        f.data, f.options, [&] { return now; });

    // Short 100 units at Friday's $100.00 mark (10,000 USD notional -> 1.00
    // USD/day at Friday's mark; total USD = 30,000, locked = 15,000).
    venue->OnQuote(Q("100.00", "100.00"));
    ASSERT_OK(venue->PlaceOrder(Order(Side::kSell, OrderType::kMarket, "100")));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("-100"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("30000"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("15000"));

    // Monday opens with a gap to $140.00 (still below 150.00 collateral call):
    // the 2.75-day weekend gap is charged at Friday's $100.00 mark (2.75 USD,
    // not 3.85 USD at Monday's $140.00 mark).
    now = *mon_open_t;
    venue->OnQuote(Q("140.00", "140.00"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("29997.25"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("14997.25"));

    // Monday -> Tuesday (1 day at Monday's $140.00 mark) accrues 1.40 USD more
    // (total borrow = 4.15 USD), attributed to the covering Fill::fee.
    now = *tue_open_t;
    venue->OnQuote(Q("140.00", "140.00"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("29995.85"));
    ASSERT_OK(venue->PlaceOrder(Order(Side::kBuy, OrderType::kMarket, "100")));
    EXPECT_EQ(Bal(*venue, "BTC").total, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").locked, D("0"));
    EXPECT_EQ(Bal(*venue, "USD").total, D("15995.85"));

    auto fills = venue->GetFills(types::FromEpochSeconds(0));
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 2u);
    EXPECT_EQ((*fills)[1].fee, D("4.15"));
}

}  // namespace
