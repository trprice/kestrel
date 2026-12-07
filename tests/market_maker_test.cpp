#include "kestrel/strategy/market_maker.hpp"

#include <algorithm>
#include <map>
#include <tuple>

#include "kestrel/util/json.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using kestrel::testing::RecordingVenue;
using strategy::MarketMaker;
using strategy::MarketMakerParams;
using trading::CancelOutcome;
using types::OrderState;
using types::Side;

constexpr const char* kSymbol = "ZEC/USDT";

class CancelVenue : public RecordingVenue {
   public:
    types::Result<CancelOutcome> CancelOrder(const std::string& id) override {
        cancelled.push_back(id);
        if (auto it = outcomes.find(id); it != outcomes.end()) {
            return it->second;
        }
        return outcome;
    }
    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override {
        cancels_before.push_back(cancelled.size());
        return RecordingVenue::PlaceOrder(request);
    }
    using RecordingVenue::GetOrder;
    types::Result<types::OrderStatus> GetOrder(
        const std::string& order_id) override {
        checked_orders.push_back(order_id);
        if (on_get_order) {
            on_get_order(order_id);
        }
        return RecordingVenue::GetOrder(order_id);
    }
    types::Result<std::vector<types::Balance>> GetBalances() override {
        if (on_get_balances) {
            on_get_balances();
        }
        return RecordingVenue::GetBalances();
    }

    types::Result<CancelOutcome> outcome = CancelOutcome::kCancelled;
    std::map<std::string, types::Result<CancelOutcome>> outcomes;
    std::vector<std::string> cancelled;
    std::vector<std::string> checked_orders;
    std::function<void(const std::string&)> on_get_order;
    std::function<void()> on_get_balances;
    // For each order placed, how many cancels had been sent before it.
    std::vector<std::size_t> cancels_before;
};

class FakeContext : public strategy::Context {
   public:
    types::Timestamp Now() const override { return now; }
    trading::TradingVenue& Venue() override { return venue; }
    types::Result<types::SymbolInfo> SymbolInfo(const types::Symbol&) override {
        return types::SymbolInfo{
            kSymbol, D("0.01"), D("0.001"), D("0.001"), {}};
    }
    std::span<const types::Bar> Bars(const types::Symbol&,
                                     types::Timeframe) const override {
        return {};
    }

    strategy::StateStore* State() override { return state; }

    types::Timestamp now = types::FromEpochSeconds(1000);
    CancelVenue venue;
    strategy::StateStore* state = nullptr;
};

// An in-memory StateStore, which can be made to fail.
class MemoryStore : public strategy::StateStore {
   public:
    types::Result<std::optional<std::string>> Load(
        const std::string& key) override {
        if (fail_load) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        auto it = values.find(key);
        return it == values.end() ? std::optional<std::string>()
                                  : std::optional(it->second);
    }
    types::Result<void> Save(const std::string& key,
                             const std::string& value) override {
        ++saves;
        if (fail_save) {
            return types::MakeError(types::ErrorCategory::kTimeout, "slow");
        }
        values[key] = value;
        return {};
    }
    types::Result<void> Erase(const std::string& key) override {
        values.erase(key);
        return {};
    }

    std::map<std::string, std::string> values;
    bool fail_load = false;
    bool fail_save = false;
    int saves = 0;  // attempts
};

MarketMakerParams Params() {
    MarketMakerParams p;
    p.symbol = kSymbol;
    p.quantity = D("0.5");
    p.half_spread_bps = D("10");
    p.max_inventory = D("2");
    p.requote_bps = D("5");
    return p;
}

types::Quote QuoteOf(const char* bid, const char* ask,
                     const char* symbol = kSymbol) {
    types::Quote q;
    q.symbol = symbol;
    q.bid = D(bid);
    q.ask = D(ask);
    return q;
}

types::Fill FillOf(Side side, const char* quantity, const char* order_id = "") {
    types::Fill f;
    f.symbol = kSymbol;
    f.side = side;
    f.quantity = D(quantity);
    f.price = D("100");
    f.order_id = order_id;
    return f;
}

types::OrderStatus StatusOf(const char* id, OrderState state) {
    types::OrderStatus s;
    s.order_id = id;
    s.state = state;
    return s;
}

// A strategy that starts holding `held` base units, with the context ready.
struct Maker {
    explicit Maker(const char* held = "1", MarketMakerParams p = Params(),
                   strategy::StateStore* store = nullptr)
        : strategy(std::move(p)) {
        context.state = store;
        if (D(held).Sign() > 0) {
            context.venue.balances = {{"ZEC", D(held), D(held), D("0")},
                                      {"USDT", D("1000"), D("1000"), D("0")}};
        }
        strategy.OnStart(context);
    }
    void Quote(const char* bid, const char* ask) {
        strategy.OnQuote(context, QuoteOf(bid, ask));
    }
    const std::vector<types::OrderRequest>& Orders() const {
        return context.venue.orders;
    }

    FakeContext context;
    MarketMaker strategy;
};

TEST(MarketMakerTest, RejectsBadParameters) {
    for (auto change : std::vector<void (*)(MarketMakerParams&)>{
             [](MarketMakerParams& p) { p.quantity = D("0"); },
             [](MarketMakerParams& p) { p.half_spread_bps = D("0"); },
             [](MarketMakerParams& p) { p.max_inventory = D("0.1"); },
             [](MarketMakerParams& p) { p.skew_bps = D("-1"); },
             [](MarketMakerParams& p) { p.requote_bps = D("-1"); },
             [](MarketMakerParams& p) { p.requote_toward_bps = D("-1"); },
             [](MarketMakerParams& p) {
                 p.max_quote_age = std::chrono::milliseconds(-1);
             },
             [](MarketMakerParams& p) { p.vol_multiplier = D("-1"); },
             [](MarketMakerParams& p) {
                 p.vol_multiplier = D("1");
                 p.vol_window = std::chrono::milliseconds(0);
             },
             [](MarketMakerParams& p) { p.max_half_spread_bps = D("-1"); },
             [](MarketMakerParams& p) { p.microprice_weight = D("-0.1"); },
             [](MarketMakerParams& p) { p.microprice_weight = D("1.1"); },
             [](MarketMakerParams& p) { p.flow_pull_imbalance = D("-0.1"); },
             [](MarketMakerParams& p) { p.flow_pull_imbalance = D("1.1"); },
             [](MarketMakerParams& p) {
                 p.flow_pull_imbalance = D("0.5");
                 p.flow_window = std::chrono::milliseconds(0);
             },
             [](MarketMakerParams& p) { p.max_half_spread_bps = D("5"); },
             [](MarketMakerParams& p) {
                 p.quiet_pull = std::chrono::milliseconds(-1);
             },
             [](MarketMakerParams& p) { p.skew_power = D("0.5"); },
             [](MarketMakerParams& p) { p.skew_power = D("5"); },
             [](MarketMakerParams& p) { p.levels = 0; },
             [](MarketMakerParams& p) { p.levels = 11; },
             [](MarketMakerParams& p) { p.level_step_bps = D("-1"); },
             [](MarketMakerParams& p) {
                 p.skew_age = std::chrono::milliseconds(-1);
             }}) {
        auto p = Params();
        change(p);
        EXPECT_THROW(MarketMaker{p}, std::invalid_argument);
    }
}

// Its starting inventory is the account's, quoted around but not bought: the
// risk gate must not take it over (Strategy::AdoptedPositions).
TEST(MarketMakerTest, AdoptsNothingOfItsStartingInventory) {
    Maker m("2");
    EXPECT_EQ(m.strategy.HeldPositions()->at("ZEC/USDT"), D("2"));
    EXPECT_TRUE(m.strategy.AdoptedPositions().empty());
}

TEST(MarketMakerTest, AsksForQuotesOnly) {
    MarketMaker strategy(Params());
    const auto needs = strategy.Needs();
    EXPECT_TRUE(needs.quotes);
    EXPECT_TRUE(needs.bar_timeframes.empty());
    EXPECT_EQ(needs.symbols, std::vector<types::Symbol>{kSymbol});
}

TEST(MarketMakerTest, QuotesBothSidesAroundTheMid) {
    Maker m;
    m.Quote("99.99", "100.01");  // mid 100, so 10 bps is 0.10
    ASSERT_EQ(m.Orders().size(), 2u);
    EXPECT_EQ(m.Orders()[0].side, Side::kBuy);
    EXPECT_EQ(m.Orders()[0].type, types::OrderType::kLimit);
    EXPECT_EQ(m.Orders()[0].limit_price, D("99.90"));
    EXPECT_EQ(m.Orders()[0].quantity, D("0.5"));
    EXPECT_EQ(m.Orders()[1].side, Side::kSell);
    EXPECT_EQ(m.Orders()[1].limit_price, D("100.10"));
}

TEST(MarketMakerTest, RoundsTheBidDownAndTheAskUp) {
    // The bid rounds down and the ask up, so rounding never narrows the spread.
    Maker m;
    m.Quote("99.98", "100.03");  // mid 100.005: +-0.100005
    ASSERT_EQ(m.Orders().size(), 2u);
    EXPECT_EQ(m.Orders()[0].limit_price, D("99.90"));
    EXPECT_EQ(m.Orders()[1].limit_price, D("100.11"));
}

TEST(MarketMakerTest, CentresOnTheMicropriceByItsWeight) {
    // Mid 100.00; 1 bid against 3 offered puts the microprice at
    // (99.90 * 3 + 100.10 * 1) / 4 = 99.95, towards the thin bid.
    auto quote = QuoteOf("99.90", "100.10");
    quote.bid_size = D("1");
    quote.ask_size = D("3");
    for (const auto& [weight, bid, ask] :
         std::vector<std::tuple<const char*, const char*, const char*>>{
             {"1", "99.85", "100.05"},     // centre 99.95, +-0.10
             {"0.5", "99.87", "100.08"},   // centre 99.975
             {"0", "99.90", "100.10"}}) {  // the mid
        auto p = Params();
        p.microprice_weight = D(weight);
        Maker m("1", p);
        m.strategy.OnQuote(m.context, quote);
        ASSERT_EQ(m.Orders().size(), 2u) << weight;
        EXPECT_EQ(m.Orders()[0].limit_price, D(bid)) << weight;
        EXPECT_EQ(m.Orders()[1].limit_price, D(ask)) << weight;
    }
}

TEST(MarketMakerTest, UsesTheMidWhenTheQuoteHasNoSizes) {
    auto p = Params();
    p.microprice_weight = D("1");
    Maker m("1", p);
    m.Quote("99.90", "100.10");
    ASSERT_EQ(m.Orders().size(), 2u);
    EXPECT_EQ(m.Orders()[0].limit_price, D("99.90"));
    EXPECT_EQ(m.Orders()[1].limit_price, D("100.10"));
}

// The book at 99.99 / 100.01 with the last trade, as a merged quote carries it.
types::Quote TradeQuote(const char* size, std::optional<Side> taker,
                        std::int64_t trade_ms) {
    auto q = QuoteOf("99.99", "100.01");
    q.last = D("100.00");
    q.last_size = D(size);
    q.last_taker_side = taker;
    q.exchange_time = types::Timestamp(std::chrono::milliseconds(trade_ms));
    return q;
}

MarketMakerParams FlowParams() {
    auto p = Params();
    p.flow_pull_imbalance = D("0.5");
    p.flow_window = std::chrono::seconds(5);
    return p;
}

TEST(MarketMakerTest, PullsTheBidWhileSellersHitIt) {
    Maker m("1", FlowParams());
    // The first quote's trade came before the strategy listened.
    m.strategy.OnQuote(m.context, TradeQuote("1", Side::kSell, 1));
    ASSERT_EQ(m.Orders().size(), 2u);

    m.context.now += std::chrono::seconds(1);
    m.strategy.OnQuote(m.context, TradeQuote("1", Side::kSell, 2));
    EXPECT_EQ(m.context.venue.cancelled, std::vector<std::string>{"order-1"});
    EXPECT_EQ(m.Orders().size(), 2u);  // the ask stays

    // A book update repeats the trade; it is not counted again, and the bid
    // stays off while the trade is in the window.
    m.context.now += std::chrono::seconds(3);
    m.strategy.OnQuote(m.context, TradeQuote("1", Side::kSell, 2));
    EXPECT_EQ(m.Orders().size(), 2u);

    // Five seconds on, the trade has left the window.
    m.context.now += std::chrono::seconds(2);
    m.strategy.OnQuote(m.context, TradeQuote("1", Side::kSell, 2));
    ASSERT_EQ(m.Orders().size(), 3u);
    EXPECT_EQ(m.Orders()[2].side, Side::kBuy);
}

TEST(MarketMakerTest, PullsTheAskWhileBuyersLiftIt) {
    Maker m("1", FlowParams());
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);
    // The sale alone pulls the bid; then bought 3 against 1 sold is +0.5, at
    // the threshold: the ask goes and the bid comes back.
    m.strategy.OnQuote(m.context, TradeQuote("1", Side::kSell, 1));
    m.strategy.OnQuote(m.context, TradeQuote("3", Side::kBuy, 2));
    EXPECT_EQ(m.context.venue.cancelled,
              (std::vector<std::string>{"order-1", "order-2"}));
    ASSERT_EQ(m.Orders().size(), 3u);
    EXPECT_EQ(m.Orders()[2].side, Side::kBuy);
}

TEST(MarketMakerTest, QuotesTheBidAgainOnceTheFlowEvensOut) {
    Maker m("1", FlowParams());
    m.Quote("99.99", "100.01");
    m.strategy.OnQuote(m.context, TradeQuote("1", Side::kSell, 1));
    EXPECT_EQ(m.context.venue.cancelled, std::vector<std::string>{"order-1"});
    // Sold 1, bought 2: +0.33, inside 0.5 either way.
    m.strategy.OnQuote(m.context, TradeQuote("2", Side::kBuy, 2));
    ASSERT_EQ(m.Orders().size(), 3u);
    EXPECT_EQ(m.Orders()[2].side, Side::kBuy);
    // A trade without a side is not counted: still +0.33.
    m.strategy.OnQuote(m.context, TradeQuote("5", std::nullopt, 3));
    EXPECT_EQ(m.context.venue.cancelled.size(), 1u);
    EXPECT_EQ(m.Orders().size(), 3u);
}

TEST(MarketMakerTest, IgnoresOrderFlowByDefault) {
    Maker m;
    m.Quote("99.99", "100.01");
    m.strategy.OnQuote(m.context, TradeQuote("1", Side::kSell, 1));
    m.strategy.OnQuote(m.context, TradeQuote("1", Side::kSell, 2));
    EXPECT_TRUE(m.context.venue.cancelled.empty());
}

TEST(MarketMakerTest, LeavesAQuoteAloneUntilTheTargetMovesEnough) {
    Maker m;
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);

    m.Quote("100.02", "100.04");  // mid 100.03: 0.03 < 5 bps (0.05)
    EXPECT_EQ(m.Orders().size(), 2u);
    EXPECT_TRUE(m.context.venue.cancelled.empty());

    m.Quote("100.09", "100.11");  // mid 100.10: 0.10 >= 0.05, both replaced
    EXPECT_EQ(m.context.venue.cancelled,
              (std::vector<std::string>{"order-1", "order-2"}));
    ASSERT_EQ(m.Orders().size(), 4u);
    EXPECT_EQ(m.Orders()[2].limit_price, D("99.99"));  // 100.10 - 0.1001
    EXPECT_EQ(m.Orders()[3].limit_price, D("100.21"));
}

TEST(MarketMakerTest, ReplacesAQuoteTheMarketMovesTowardsSooner) {
    auto p = Params();  // requote_bps 5
    p.requote_toward_bps = D("0");
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);  // 99.90 / 100.10

    // Mid 100.03: the bid's target (99.92) moved 0.02 away from it, under
    // 5 bps, so it stays; the ask's (100.14) moved towards it, so it goes.
    m.Quote("100.02", "100.04");
    EXPECT_EQ(m.context.venue.cancelled, std::vector<std::string>{"order-2"});
    ASSERT_EQ(m.Orders().size(), 3u);
    EXPECT_EQ(m.Orders()[2].side, Side::kSell);
    EXPECT_EQ(m.Orders()[2].limit_price, D("100.14"));

    // Back down to mid 100.01: now the bid's target (99.90) is still at it,
    // and the ask's (100.11) moved 0.03 away, under 5 bps: nothing changes.
    m.Quote("100.00", "100.02");
    EXPECT_EQ(m.Orders().size(), 3u);

    // Mid 99.995: the bid's target falls a tick below it (99.89), and goes;
    // the ask's (100.10) is 0.04 away, under 5 bps, and stays.
    m.Quote("99.99", "100.00");
    EXPECT_EQ(m.context.venue.cancelled,
              (std::vector<std::string>{"order-2", "order-1"}));
    ASSERT_EQ(m.Orders().size(), 4u);
    EXPECT_EQ(m.Orders()[3].limit_price, D("99.89"));
}

// A quote at the best bid keeps its place in the queue when its target moves
// away, but not when the market moves towards it.
TEST(MarketMakerTest, KeepAtTouchHoldsAQuoteAtTheBestPrice) {
    for (const bool keep : {false, true}) {
        auto p = Params();  // requote_bps 5 both ways
        p.keep_at_touch = keep;
        Maker m("1", p);
        m.Quote("99.99", "100.01");  // 99.90 / 100.10
        ASSERT_EQ(m.Orders().size(), 2u);
        // Our 99.90 is now the best bid, and the asks lifted to 100.30: mid
        // 100.10, the bid's target 99.99 moved 0.09 away; the ask's 100.21
        // moved 0.11 towards our 100.10.
        m.Quote("99.90", "100.30");
        const auto expected =
            keep ? std::vector<std::string>{"order-2"}
                 : std::vector<std::string>{"order-1", "order-2"};
        EXPECT_EQ(m.context.venue.cancelled, expected) << keep;
    }
    auto p = Params();
    p.keep_at_touch = true;
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    // At the touch, but the market fell to it: mid 99.81, target 99.71 is
    // 0.19 under our 99.90, a move towards it, so it is replaced.
    m.Quote("99.90", "99.92");
    EXPECT_EQ(m.context.venue.cancelled.front(), "order-1");

    // A quote at the touch is still pulled when it no longer fits the room:
    // bought up to the limit, the bid has none.
    Maker full("1", p);
    full.Quote("99.99", "100.01");
    full.strategy.OnFill(full.context, FillOf(Side::kBuy, "2"));
    full.Quote("99.90", "100.30");
    EXPECT_NE(std::ranges::find(full.context.venue.cancelled, "order-1"),
              full.context.venue.cancelled.end());
}

// A quote computed inside a wide spread: 1 bps of a mid of 100 is 0.01, so
// 99.99 / 100.01 inside a book of 99.80 / 100.20.
TEST(MarketMakerTest, TouchHoldsAComputedPriceToTheBestPrice) {
    using Touch = MarketMakerParams::Touch;
    const std::vector<std::tuple<Touch, const char*, const char*>> cases = {
        {Touch::kCompute, "99.99", "100.01"},
        {Touch::kJoin, "99.80", "100.20"},
        {Touch::kImprove, "99.81", "100.19"}};
    for (const auto& [touch, bid, ask] : cases) {
        auto p = Params();
        p.half_spread_bps = D("1");
        p.touch = touch;
        Maker m("1", p);
        m.Quote("99.80", "100.20");
        ASSERT_EQ(m.Orders().size(), 2u);
        EXPECT_EQ(m.Orders()[0].limit_price, D(bid));
        EXPECT_EQ(m.Orders()[1].limit_price, D(ask));
    }
    // A computed price behind the touch is left there.
    auto p = Params();  // 10 bps: 99.90 / 100.10
    p.touch = Touch::kJoin;
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders()[0].limit_price, D("99.90"));
    EXPECT_EQ(m.Orders()[1].limit_price, D("100.10"));
}

TEST(MarketMakerTest, ImproveDoesNotStepOverItsOwnQuote) {
    auto p = Params();
    p.half_spread_bps = D("1");
    p.requote_bps = D("0");  // a tick's move would replace it
    p.touch = MarketMakerParams::Touch::kImprove;
    Maker m("1", p);
    m.Quote("99.80", "100.20");  // 99.81 / 100.19
    ASSERT_EQ(m.Orders().size(), 2u);
    // Our own quotes are now the touch: they are not improved on again.
    m.Quote("99.81", "100.19");
    EXPECT_EQ(m.Orders().size(), 2u);
    EXPECT_TRUE(m.context.venue.cancelled.empty());
    // The bid fills, but a delayed book still shows it at 99.81: the new bid
    // goes back there rather than a tick above our own departed quote.
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5", "order-1"));
    auto filled = StatusOf("order-1", OrderState::kFilled);
    filled.filled_quantity = D("0.5");
    m.strategy.OnOrderUpdate(m.context, filled);
    m.Quote("99.81", "100.19");
    ASSERT_EQ(m.Orders().size(), 3u);
    EXPECT_EQ(m.Orders()[2].side, Side::kBuy);
    EXPECT_EQ(m.Orders()[2].limit_price, D("99.81"));
}

TEST(MarketMakerTest, ImproveJoinsASpreadTooNarrowToImprove) {
    // Centred on the microprice of 99.99 x 9 / 100.01 x 1, 100.008, with a
    // tiny half-spread the bid computes to 100.00, one tick inside a
    // two-tick spread. Improving both sides there would leave no tick
    // between them, so it joins the best bid instead.
    for (const auto touch : {MarketMakerParams::Touch::kCompute,
                             MarketMakerParams::Touch::kImprove}) {
        auto p = Params();
        p.half_spread_bps = D("0.1");
        p.microprice_weight = D("1");
        p.touch = touch;
        Maker m("1", p);
        auto quote = QuoteOf("99.99", "100.01");
        quote.bid_size = D("9");
        quote.ask_size = D("1");
        m.strategy.OnQuote(m.context, quote);
        ASSERT_EQ(m.Orders().size(), 2u);
        EXPECT_EQ(m.Orders()[0].limit_price,
                  D(touch == MarketMakerParams::Touch::kCompute ? "100.00"
                                                                : "99.99"));
        EXPECT_EQ(m.Orders()[1].limit_price, D("100.01"));  // at the touch
    }
}

TEST(MarketMakerTest, PullsItsQuotesWhenTheFeedGoesQuiet) {
    auto p = Params();
    p.quiet_pull = std::chrono::milliseconds(2000);
    Maker m("1", p);
    // A timer a quarter of the quiet time (500 ms), held to 100 ms - 1 s.
    EXPECT_EQ(m.strategy.Needs().timer_interval,
              std::chrono::milliseconds(500));
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);
    m.context.now += std::chrono::milliseconds(1999);
    m.strategy.OnTimer(m.context);
    EXPECT_TRUE(m.context.venue.cancelled.empty());
    m.context.now += std::chrono::milliseconds(1);
    m.strategy.OnTimer(m.context);
    EXPECT_EQ(m.context.venue.cancelled,
              (std::vector<std::string>{"order-1", "order-2"}));
    // Still quiet: nothing more to do.
    m.context.now += std::chrono::seconds(5);
    m.strategy.OnTimer(m.context);
    EXPECT_EQ(m.context.venue.cancelled.size(), 2u);
    // The next quote puts them back.
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders().size(), 4u);
}

TEST(MarketMakerTest, AQuietPullWaitsOutACancelThatLostToAFill) {
    auto p = Params();
    p.quiet_pull = std::chrono::milliseconds(1000);
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    m.context.venue.outcome = CancelOutcome::kAlreadyFilled;
    m.context.now += std::chrono::seconds(1);
    m.strategy.OnTimer(m.context);  // both cancels lose to fills
    EXPECT_EQ(m.context.venue.cancelled.size(), 2u);
    // Until the venue settles them, a tick does not cancel them again.
    m.context.now += std::chrono::milliseconds(250);
    m.strategy.OnTimer(m.context);
    EXPECT_EQ(m.context.venue.cancelled.size(), 2u);
    for (const char* id : {"order-1", "order-2"}) {
        auto filled = StatusOf(id, OrderState::kFilled);
        filled.filled_quantity = D("0.5");
        m.strategy.OnFill(
            m.context,
            FillOf(id == std::string("order-1") ? Side::kBuy : Side::kSell,
                   "0.5", id));
        m.strategy.OnOrderUpdate(m.context, filled);
    }
    m.context.now += std::chrono::milliseconds(250);
    m.strategy.OnTimer(m.context);  // settled: nothing left to pull
    EXPECT_EQ(m.context.venue.cancelled.size(), 2u);
    m.context.venue.outcome = CancelOutcome::kCancelled;
    m.Quote("99.99", "100.01");  // and quoting resumes
    EXPECT_EQ(m.Orders().size(), 4u);
}

TEST(MarketMakerTest, NeverPullsForQuietWithoutTheOption) {
    Maker m;
    EXPECT_EQ(m.strategy.Needs().timer_interval, std::chrono::milliseconds(0));
    m.Quote("99.99", "100.01");
    m.context.now += std::chrono::hours(1);
    m.strategy.OnTimer(m.context);
    EXPECT_TRUE(m.context.venue.cancelled.empty());
}

TEST(MarketMakerTest, QuotesSeveralLevelsAStepApartWithinTheRoom) {
    auto p = Params();  // 10 bps, quantity 0.5, max_inventory 2
    p.levels = 3;
    Maker m("1", p);  // room to buy 2, to sell the 1 held
    m.Quote("99.99", "100.01");
    std::vector<std::pair<Side, std::string>> placed;
    for (const auto& order : m.Orders()) {
        placed.emplace_back(order.side,
                            order.limit_price->Normalized().ToString());
    }
    // A step of half_spread_bps (0.10): three bids, and asks for the 1 held.
    EXPECT_EQ(placed, (std::vector<std::pair<Side, std::string>>{
                          {Side::kBuy, "99.9"},
                          {Side::kSell, "100.1"},
                          {Side::kBuy, "99.8"},
                          {Side::kSell, "100.2"},
                          {Side::kBuy, "99.7"}}));
    for (const auto& order : m.Orders()) {
        EXPECT_EQ(order.quantity, D("0.5"));
    }
}

TEST(MarketMakerTest, LevelsTakeTheirOwnStep) {
    auto p = Params();
    p.levels = 2;
    p.level_step_bps = D("5");
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 4u);
    EXPECT_EQ(m.Orders()[2].limit_price, D("99.85"));
    EXPECT_EQ(m.Orders()[3].limit_price, D("100.15"));
}

TEST(MarketMakerTest, AFillOnADeeperLevelLeavesTheOthersAlone) {
    auto p = Params();
    p.levels = 2;
    Maker m("1", p);
    m.Quote("99.99", "100.01");  // bids order-1 99.90, order-3 99.80
    ASSERT_EQ(m.Orders().size(), 4u);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5", "order-3"));
    auto filled = StatusOf("order-3", OrderState::kFilled);
    filled.filled_quantity = D("0.5");
    m.strategy.OnOrderUpdate(m.context, filled);
    // The same book: the touch's bid stays, and the second level is quoted
    // again, room allowing (1.5 held of a 3 maximum: 1.5 left).
    m.Quote("99.99", "100.01");
    EXPECT_TRUE(m.context.venue.cancelled.empty());
    ASSERT_EQ(m.Orders().size(), 5u);
    EXPECT_EQ(m.Orders()[4].side, Side::kBuy);
    EXPECT_EQ(m.Orders()[4].limit_price, D("99.80"));
}

TEST(MarketMakerTest, ALevelTheRoomNoLongerCoversIsPulledBeforeAnyIsPlaced) {
    auto p = Params();  // quantity 0.5, max_inventory 2
    p.levels = 3;
    Maker m("1", p);
    m.Quote("99.99", "100.01");  // bids order-1, order-3, order-5: 1.5
    ASSERT_EQ(m.Orders().size(), 5u);
    // The touch's bid fills, and another 0.5 is bought elsewhere: room 1.
    // The touch takes 0.5 again and order-3 its 0.5, so order-5 no longer
    // fits; it is pulled before the touch's new bid is sent.
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5", "order-1"));
    auto filled = StatusOf("order-1", OrderState::kFilled);
    filled.filled_quantity = D("0.5");
    m.strategy.OnOrderUpdate(m.context, filled);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.cancelled, std::vector<std::string>{"order-5"});
    ASSERT_GT(m.Orders().size(), 5u);
    EXPECT_EQ(m.Orders()[5].side, Side::kBuy);
    EXPECT_EQ(m.Orders()[5].limit_price, D("99.90"));
    EXPECT_EQ(m.context.venue.cancels_before[5], 1u);  // order-5 went first
}

TEST(MarketMakerTest, AQuietPullCancelsEveryLevel) {
    auto p = Params();
    p.levels = 2;
    p.quiet_pull = std::chrono::milliseconds(1000);
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    m.context.now += std::chrono::seconds(1);
    m.strategy.OnTimer(m.context);
    EXPECT_EQ(m.context.venue.cancelled.size(), 4u);
}

TEST(MarketMakerTest, ReplacesAQuoteOlderThanTheMaximumAge) {
    auto p = Params();
    p.max_quote_age = std::chrono::milliseconds(5000);
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    m.context.now += std::chrono::seconds(4);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders().size(), 2u);
    m.context.now += std::chrono::seconds(2);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders().size(), 4u);
}

TEST(MarketMakerTest, LeansAwayFromTheHeavySideOfTheInventory) {
    auto p = Params();
    p.skew_bps = D("20");
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1"));  // half of the max
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);
    // 10 bps of lean: reservation 99.90, so the bid is 99.80 and the ask
    // 100.00 (still behind the touch).
    EXPECT_EQ(m.Orders()[0].limit_price, D("99.80"));
    EXPECT_EQ(m.Orders()[1].limit_price, D("100.00"));
}

TEST(MarketMakerTest, ASkewPowerLeansLittleOnASmallPositionAndHardOnALarge) {
    auto p = Params();
    p.skew_bps = D("20");
    p.skew_power = D("2");
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1"));  // half of the max
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);
    // A lean of 0.5 squared, 0.25: 5 bps, reservation 99.95.
    EXPECT_EQ(m.Orders()[0].limit_price, D("99.85"));
    EXPECT_EQ(m.Orders()[1].limit_price, D("100.05"));
    // At the full max the lean is 1 either way: 20 bps, reservation 99.80.
    Maker full("1", p);
    full.strategy.OnFill(full.context, FillOf(Side::kBuy, "2"));
    full.Quote("99.99", "100.01");
    ASSERT_FALSE(full.Orders().empty());
    EXPECT_EQ(full.Orders()[0].side, Side::kSell);  // no room to buy
    EXPECT_EQ(full.Orders()[0].limit_price, D("100.00"));
}

TEST(MarketMakerTest, TheSkewGrowsWithHowLongThePositionIsHeld) {
    auto p = Params();
    p.requote_bps = D("0");  // any move replaces the quote
    p.skew_bps = D("20");
    p.skew_age = std::chrono::minutes(10);
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1"));  // lean 0.5
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders()[0].limit_price, D("99.80"));  // 10 bps, as linear
    // Five minutes held: x1.5, 15 bps, the bid at 99.75.
    m.context.now += std::chrono::minutes(5);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders().back().side, Side::kBuy);
    EXPECT_EQ(m.Orders().back().limit_price, D("99.75"));
    // Past the age it stops growing at x2: 20 bps, the bid at 99.70.
    m.context.now += std::chrono::minutes(20);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders().back().limit_price, D("99.70"));
    const auto placed = m.Orders().size();
    m.context.now += std::chrono::hours(1);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders().size(), placed);  // unchanged
}

TEST(MarketMakerTest, TheHoldingClockStartsAtHalfAQuoteAndResetsWhenFlat) {
    auto p = Params();  // quantity 0.5
    p.skew_bps = D("20");
    p.skew_age = std::chrono::minutes(10);
    p.requote_bps = D("0");
    Maker m("1", p);
    // 0.2 is under half a quote's size: not held, however long.
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.2"));
    m.context.now += std::chrono::minutes(30);
    m.Quote("99.99", "100.01");
    // Lean 0.1, 2 bps: reservation 99.98, the bid 99.88.
    EXPECT_EQ(m.Orders()[0].limit_price, D("99.88"));
    // Now held from here: no age yet.
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.8"));  // lean 0.5
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders().back().side, Side::kSell);
    // Back to flat and long again: the clock starts over.
    m.context.now += std::chrono::minutes(30);
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "1"));
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1"));
    Maker fresh("1", p);
    fresh.strategy.OnFill(fresh.context, FillOf(Side::kBuy, "1"));
    fresh.Quote("99.99", "100.01");
    m.Quote("99.99", "100.01");
    // Both just started holding: the same 10 bps of skew, the same bid.
    const auto bid_of = [](const Maker& maker) {
        for (auto it = maker.Orders().rbegin(); it != maker.Orders().rend();
             ++it) {
            if (it->side == Side::kBuy) {
                return *it->limit_price;
            }
        }
        return D("0");
    };
    EXPECT_EQ(bid_of(m), D("99.80"));
    EXPECT_EQ(bid_of(fresh), D("99.80"));
}

TEST(MarketMakerTest, AFullQuoteLessABaseFeeIsHeld) {
    // Binance.US takes a buy's fee in the coin: 0.5 bought leaves 0.4995.
    auto p = Params();
    p.skew_bps = D("20");
    p.skew_age = std::chrono::minutes(10);
    Maker m("1", p);
    auto fill = FillOf(Side::kBuy, "0.5");
    fill.fee = D("0.0005");
    fill.fee_asset = "ZEC";
    m.strategy.OnFill(m.context, fill);
    m.context.now += std::chrono::minutes(10);
    m.Quote("99.99", "100.01");
    // Lean 0.24975, doubled by the age: 9.99 bps, reservation 99.9001.
    EXPECT_EQ(m.Orders()[0].limit_price, D("99.80"));
}

TEST(MarketMakerTest, PowerAndAgeTogetherLeanAShortPositionUp) {
    // Short below the start (held 2, sold 1): the quotes lean up.
    auto p = Params();
    p.skew_bps = D("20");
    p.skew_power = D("2");
    p.skew_age = std::chrono::minutes(10);
    Maker m("2", p);
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "1"));  // lean -0.5
    m.context.now += std::chrono::minutes(10);
    m.Quote("99.99", "100.01");
    // -0.5 squared keeps its sign, -0.25, doubled: -10 bps, reservation
    // 100.10, so the bid 100.00 and the ask 100.20.
    ASSERT_EQ(m.Orders().size(), 2u);
    EXPECT_EQ(m.Orders()[0].limit_price, D("100.00"));
    EXPECT_EQ(m.Orders()[1].limit_price, D("100.20"));
}

// Volatility scaling over a one-minute window, requoting on any tick's move.
MarketMakerParams VolParams(const char* multiplier) {
    auto p = Params();
    p.vol_multiplier = D(multiplier);
    p.vol_window = std::chrono::minutes(1);
    p.requote_bps = D("0");
    return p;
}

TEST(MarketMakerTest, KeepsTheBaseSpreadUntilTheVolatilityWindowFills) {
    Maker m("1", VolParams("100"));
    for (int i = 0; i < 59; ++i) {
        m.Quote(i % 2 ? "100.19" : "99.99", i % 2 ? "100.21" : "100.01");
        m.context.now += std::chrono::seconds(1);
    }
    // 59 seconds of 20 bps swings, but less than the window: still 10 bps.
    m.Quote("99.99", "100.01");
    const auto& orders = m.Orders();
    ASSERT_GE(orders.size(), 2u);
    EXPECT_EQ(orders[orders.size() - 2].limit_price, D("99.90"));
    EXPECT_EQ(orders.back().limit_price, D("100.10"));
}

TEST(MarketMakerTest, StaysAtTheBaseSpreadInACalmMarket) {
    Maker m("1", VolParams("100"));
    for (int i = 0; i <= 120; ++i) {
        m.Quote("99.99", "100.01");
        m.context.now += std::chrono::seconds(1);
    }
    ASSERT_EQ(m.Orders().size(), 2u);  // never replaced
    EXPECT_EQ(m.Orders()[0].limit_price, D("99.90"));
    EXPECT_EQ(m.Orders()[1].limit_price, D("100.10"));
}

TEST(MarketMakerTest, WidensWithVolatilityMeasuredOverTheTimeCovered) {
    Maker m("1", VolParams("2"));
    m.Quote("99.99", "100.01");
    // A 20 bps move over a 10 minute gap: 400 bps^2 / 10 minutes is a
    // one-minute volatility of sqrt(40) = 6.32 bps, so the half-spread is
    // 2 * 6.32 = 12.65 bps of 100.20 (0.12675) rather than 10 (0.1002).
    m.context.now += std::chrono::minutes(10);
    m.Quote("100.19", "100.21");
    ASSERT_EQ(m.Orders().size(), 4u);
    EXPECT_EQ(m.Orders()[2].limit_price, D("100.07"));
    EXPECT_EQ(m.Orders()[3].limit_price, D("100.33"));

    // A second later the move has left the window, and the spread narrows.
    m.context.now += std::chrono::seconds(1);
    m.Quote("100.19", "100.21");
    ASSERT_EQ(m.Orders().size(), 6u);
    EXPECT_EQ(m.Orders()[4].limit_price, D("100.09"));
    EXPECT_EQ(m.Orders()[5].limit_price, D("100.31"));
}

TEST(MarketMakerTest, HoldsAWidenedSpreadToTheMaximum) {
    auto p = VolParams("2");
    p.max_half_spread_bps = D("11");
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    m.context.now += std::chrono::minutes(10);
    m.Quote("100.19", "100.21");  // 12.65 bps, held to 11 (0.11022)
    ASSERT_EQ(m.Orders().size(), 4u);
    EXPECT_EQ(m.Orders()[2].limit_price, D("100.08"));
    EXPECT_EQ(m.Orders()[3].limit_price, D("100.32"));
}

TEST(MarketMakerTest, NeverCrossesTheBook) {
    auto p = Params();
    p.skew_bps = D("100");
    p.half_spread_bps = D("1");
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "2"));  // at the limit
    m.Quote("99.99", "100.01");
    // The reservation falls to 99.00, but the ask is held a tick over the bid.
    ASSERT_EQ(m.Orders().size(), 1u);
    EXPECT_EQ(m.Orders()[0].side, Side::kSell);
    EXPECT_EQ(m.Orders()[0].limit_price, D("100.00"));
}

TEST(MarketMakerTest, StopsBuyingAtTheInventoryLimitAndSizesDownNearIt) {
    Maker m;
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1.8"));  // 0.2 of room
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);
    EXPECT_EQ(m.Orders()[0].side, Side::kBuy);
    EXPECT_EQ(m.Orders()[0].quantity, D("0.2"));

    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.2", "order-1"));
    m.strategy.OnOrderUpdate(m.context,
                             StatusOf("order-1", OrderState::kFilled));
    m.context.venue.orders.clear();
    m.Quote("99.99", "100.01");
    for (const auto& order : m.Orders()) {
        EXPECT_EQ(order.side, Side::kSell);  // no bid
    }
}

int CountSide(const std::vector<types::OrderRequest>& orders, Side side) {
    return static_cast<int>(
        std::ranges::count(orders, side, &types::OrderRequest::side));
}

TEST(MarketMakerTest, QuotesThatFillOnArrivalCountAgainstTheRoom) {
    Maker m;  // holds 1, may go to 3 and down to 0
    m.context.venue.ack_state = OrderState::kFilled;  // every quote fills
    // The venue cannot be asked (not "unknown order", which the balance
    // would settle past kBookUnseenAfter).
    m.context.venue.get_order_error = types::ErrorCategory::kNetwork;
    for (int i = 0; i < 10; ++i) {
        m.Quote("99.99", "100.01");  // and no OnFill has arrived yet
    }
    // 0.5 per quote: 2 of room to buy, 1 held to sell.
    EXPECT_EQ(CountSide(m.Orders(), Side::kBuy), 4);
    EXPECT_EQ(CountSide(m.Orders(), Side::kSell), 2);

    // However late the fills are, the room stays taken.
    m.context.now += std::chrono::hours(1);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders().size(), 6u);

    // An arriving buy fill moves the inventory, so it frees no buying room,
    // but there is now 0.5 more to sell.
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5", "order-1"));
    m.Quote("99.99", "100.01");
    EXPECT_EQ(CountSide(m.Orders(), Side::kBuy), 4);
    EXPECT_EQ(CountSide(m.Orders(), Side::kSell), 3);

    // The first two sells arrive: 0.5 is held, and 1.5 of buys and 0.5 of
    // sells are still on their way, so there is room for one more buy.
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.5", "order-2"));
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.5", "order-4"));
    m.Quote("99.99", "100.01");
    EXPECT_EQ(CountSide(m.Orders(), Side::kBuy), 5);
    EXPECT_EQ(CountSide(m.Orders(), Side::kSell), 3);
}

// A bid acknowledged as filled at once whose fill never reaches OnFill.
// Holding nothing, it quotes no ask.
struct LostFill : Maker {
    LostFill() : Maker("0") {
        context.venue.ack_state = OrderState::kFilled;
        Quote("99.99", "100.01");  // order-1, the bid, filled at once
        context.venue.ack_state = OrderState::kNew;
    }
    void VenueSays(const char* filled, const char* price = "99.90") {
        types::OrderStatus status = StatusOf("order-1", OrderState::kFilled);
        status.side = Side::kBuy;
        status.filled_quantity = D(filled);
        status.average_fill_price = D(price);
        context.venue.order_states["order-1"] = status;
    }
    void After(std::chrono::seconds wait) {
        context.now += wait;
        Quote("99.99", "100.01");
    }
};

TEST(MarketMakerTest, AnUnconfirmedFillIsCheckedWithTheVenueAfterAMinute) {
    LostFill m;
    m.VenueSays("0.3");  // not the 0.5 assumed
    m.After(std::chrono::seconds(30));
    EXPECT_EQ(m.context.venue.get_order_calls, 0);
    m.After(std::chrono::seconds(31));
    EXPECT_EQ(m.context.venue.get_order_calls, 1);
    m.After(std::chrono::seconds(30));  // at most once a minute
    EXPECT_EQ(m.context.venue.get_order_calls, 1);
}

TEST(MarketMakerTest, AFillLongMissingIsBookedAndALateCopySkipped) {
    LostFill m;
    m.VenueSays("0.3", "99.90");
    // Past the runner's duplicate check: the 0.3 the venue confirms is
    // booked, and with nothing else outstanding the inventory follows the
    // venue's balance.
    m.context.venue.balances = {{"ZEC", D("0.3"), D("0.3"), D("0")},
                                {"USDT", D("1000"), D("1000"), D("0")}};
    m.After(std::chrono::minutes(12));
    // 0.3 bought: room to buy 2 - 0.3 = 1.7, so full-size bids again.
    auto copy = FillOf(Side::kBuy, "0.3", "order-1");
    copy.price = D("99.90");
    m.strategy.OnFill(m.context, copy);  // the lost fill, arriving after all
    // Bought 1.4 more: 1.7 held, room 0.3, so the bid is resized to 0.3.
    // Had the copy counted again, 2.0 would be held and no bid placed.
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1.4"));
    const auto placed = m.Orders().size();
    m.After(std::chrono::seconds(1));
    ASSERT_GT(m.Orders().size(), placed);
    EXPECT_EQ(m.Orders().back().side, Side::kBuy);
    EXPECT_EQ(m.Orders().back().quantity, D("0.3"));
}

TEST(MarketMakerTest, NothingIsBookedWhileTheVenueCannotBeAsked) {
    LostFill m;
    m.context.venue.get_order_error = types::ErrorCategory::kNetwork;
    m.After(std::chrono::minutes(20));
    EXPECT_GE(m.context.venue.get_order_calls, 1);
    // Still waiting: the bid's room stays held for the 0.5, so with 1.5
    // bought there is none left.
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1.5"));
    const auto placed = m.Orders().size();
    m.After(std::chrono::seconds(1));
    for (std::size_t i = placed; i < m.Orders().size(); ++i) {
        EXPECT_NE(m.Orders()[i].side, Side::kBuy);  // 1.5 + 0.5 held: full
    }
}

TEST(MarketMakerTest, UpToFourDueOrdersAreCheckedPerQuote) {
    auto p = Params();
    p.levels = 3;  // three bids and three asks, all six filled at once
    Maker m("2", p);
    m.context.venue.ack_state = OrderState::kFilled;
    m.Quote("99.99", "100.01");
    m.context.venue.ack_state = OrderState::kNew;
    m.context.now += std::chrono::seconds(61);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.get_order_calls, 4);
    m.Quote("99.99", "100.01");  // the remaining two, on the next quote
    EXPECT_EQ(m.context.venue.get_order_calls, 6);
    m.Quote("99.99", "100.01");  // all six checked this minute
    EXPECT_EQ(m.context.venue.get_order_calls, 6);
}

TEST(MarketMakerTest, AnOrderTheVenueSaysArrivedInFullIsDropped) {
    LostFill m;
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.3", "order-1"));
    m.VenueSays("0.3");  // all 0.3 it filled has arrived
    m.After(std::chrono::seconds(61));
    m.After(std::chrono::minutes(15));
    EXPECT_EQ(m.context.venue.get_order_calls, 1);  // dropped after one look
}

TEST(MarketMakerTest, AQuoteClosedWithFillsStillToComeKeepsItsRoom) {
    Maker m;
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);  // bid order-1, ask order-2
    types::OrderStatus filled = StatusOf("order-1", OrderState::kFilled);
    filled.side = Side::kBuy;
    filled.filled_quantity = D("0.5");
    m.strategy.OnOrderUpdate(m.context, filled);  // before its OnFill
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1.5", "elsewhere"));
    m.context.venue.orders.clear();
    m.Quote("99.99", "100.01");
    // 1 + 1.5 held, and 0.5 more on its way: the limit of 3 is reached.
    EXPECT_EQ(CountSide(m.Orders(), Side::kBuy), 0);

    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5", "order-1"));
    m.Quote("99.99", "100.01");
    EXPECT_EQ(CountSide(m.Orders(), Side::kBuy), 0);  // still at the limit
}

TEST(MarketMakerTest, CannotSellWhatItDoesNotHold) {
    Maker m("0");  // flat: spot cannot go short
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 1u);
    EXPECT_EQ(m.Orders()[0].side, Side::kBuy);

    // After a buy there is something to sell.
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5", "order-1"));
    m.strategy.OnOrderUpdate(m.context,
                             StatusOf("order-1", OrderState::kFilled));
    m.Quote("99.99", "100.01");
    bool sells = false;
    for (const auto& order : m.Orders()) {
        sells |= order.side == Side::kSell;
    }
    EXPECT_TRUE(sells);
}

TEST(MarketMakerTest, PullsAQuoteThatNoLongerFits) {
    Maker m;
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);  // bid order-1, ask order-2
    // 0.4 of the bid fills, leaving 0.1 resting; other buying takes the
    // position to 1 + 1.95, leaving room for only 0.05.
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.4", "order-1"));
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1.55", "elsewhere"));
    m.Quote("99.99", "100.01");
    EXPECT_FALSE(m.context.venue.cancelled.empty());
    EXPECT_EQ(m.context.venue.cancelled.front(), "order-1");
}

TEST(MarketMakerTest, WaitsOutACancelThatLostToAFill) {
    Maker m;
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);

    m.context.venue.outcome = CancelOutcome::kAlreadyFilled;
    m.Quote("100.09", "100.11");  // both would be replaced
    EXPECT_EQ(m.context.venue.cancelled.size(), 2u);
    EXPECT_EQ(m.Orders().size(), 2u);  // no replacement while unsettled

    m.Quote("100.09", "100.11");
    EXPECT_EQ(m.context.venue.cancelled.size(), 2u);  // not cancelled again
    EXPECT_EQ(m.Orders().size(), 2u);

    // The bid's final state arrives, so it quotes again; the ask is still
    // unsettled.
    m.context.venue.outcome = CancelOutcome::kCancelled;
    m.strategy.OnOrderUpdate(m.context,
                             StatusOf("order-1", OrderState::kFilled));
    m.Quote("100.09", "100.11");
    ASSERT_EQ(m.Orders().size(), 3u);
    EXPECT_EQ(m.Orders()[2].side, Side::kBuy);
}

TEST(MarketMakerTest, AFeeInTheBaseAssetLeavesLessToSell) {
    Maker m("0");
    // A taker buy of 0.5 that paid its fee in ZEC: 0.4999 is held, and the
    // lot is 0.001, so the ask can offer 0.499 and no more.
    auto fill = FillOf(Side::kBuy, "0.5", "order-1");
    fill.fee = D("0.0001");
    fill.fee_asset = "ZEC";
    m.strategy.OnFill(m.context, fill);
    m.strategy.OnOrderUpdate(m.context,
                             StatusOf("order-1", OrderState::kFilled));
    m.Quote("99.99", "100.01");
    std::optional<types::OrderRequest> ask;
    for (const auto& order : m.Orders()) {
        if (order.side == Side::kSell) {
            ask = order;
        }
    }
    ASSERT_TRUE(ask);
    EXPECT_EQ(ask->quantity, D("0.499"));
}

TEST(MarketMakerTest, QuotesPostOnlyWhenAskedAndRetriesARefusal) {
    MarketMakerParams p = Params();
    p.post_only = true;
    Maker m("1", p);
    m.context.venue.reject_category = types::ErrorCategory::kWouldTake;
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.attempts, 2);  // both refused
    m.context.venue.reject_category.reset();
    m.Quote("99.99", "100.01");  // the same book: tried again
    ASSERT_EQ(m.Orders().size(), 2u);
    EXPECT_TRUE(m.Orders()[0].post_only);
    EXPECT_TRUE(m.Orders()[1].post_only);
}

TEST(MarketMakerTest, ARejectedPlacementPausesRetriesUntilTheIntervalOrAFill) {
    Maker m("1");
    m.context.venue.reject_orders = true;
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.attempts, 2);
    EXPECT_TRUE(m.Orders().empty());

    // Subsequent quotes within 10 s do not hammer PlaceOrder again.
    m.context.now += std::chrono::seconds(9);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.attempts, 2);

    // At 10 s, a second failure doubles the backoff to 20 s.
    m.context.now += std::chrono::seconds(1);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.attempts, 4);

    m.context.venue.reject_orders = false;
    m.context.now += std::chrono::seconds(19);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.attempts, 4);

    // At 20 s, both sides retry, succeed, and reset the backoff to 10 s.
    m.context.now += std::chrono::seconds(1);
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);

    m.strategy.OnOrderUpdate(m.context,
                             StatusOf("order-1", OrderState::kCancelled));
    m.context.venue.reject_orders = true;
    m.Quote("99.99", "100.01");  // fails once -> 10 s backoff, not 40 s
    const int after_cancel = m.context.venue.attempts;
    m.context.venue.reject_orders = false;
    m.context.now += std::chrono::seconds(10);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.attempts, after_cancel + 1);
    EXPECT_EQ(m.Orders().size(), 3u);

    // A fill clears both retry_at and the doubled backoff immediately.
    Maker on_fill("1");
    on_fill.context.venue.reject_orders = true;
    on_fill.Quote("99.99", "100.01");  // 10 s backoff
    on_fill.context.now += std::chrono::seconds(10);
    on_fill.Quote("99.99", "100.01");  // 20 s backoff
    EXPECT_EQ(on_fill.context.venue.attempts, 4);
    on_fill.context.now += std::chrono::seconds(1);
    on_fill.strategy.OnFill(on_fill.context, FillOf(Side::kSell, "0.5"));
    on_fill.Quote("99.99", "100.01");  // tries now -> 10 s backoff, not 40 s
    EXPECT_EQ(on_fill.context.venue.attempts, 6);
    on_fill.context.venue.reject_orders = false;
    on_fill.context.now += std::chrono::seconds(10);
    on_fill.Quote("99.99", "100.01");
    EXPECT_EQ(on_fill.Orders().size(), 2u);
}

TEST(MarketMakerTest, APlacementRefusedAtOnceBacksOffLikeAFailedOne) {
    Maker m("1");
    m.context.venue.ack_state = OrderState::kRejected;  // refused on arrival
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.attempts, 2);
    EXPECT_EQ(m.Orders().size(), 2u);  // sent, then refused

    // Within 10 s, no new placements.
    m.context.now += std::chrono::seconds(9);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.attempts, 2);

    // At 10 s both sides try again.
    m.context.venue.ack_state = OrderState::kNew;
    m.context.now += std::chrono::seconds(1);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.attempts, 4);
}

TEST(MarketMakerTest, QuotesAgainAfterARestingQuoteIsRejectedOrExpires) {
    Maker m;
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);
    m.strategy.OnOrderUpdate(m.context,
                             StatusOf("order-1", OrderState::kCancelled));
    m.strategy.OnOrderUpdate(m.context, StatusOf("order-2", OrderState::kNew));
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 3u);  // only the bid was lost
    EXPECT_EQ(m.Orders()[2].side, Side::kBuy);
    EXPECT_TRUE(m.context.venue.cancelled.empty());
}

TEST(MarketMakerTest, IgnoresBooksItCannotQuote) {
    Maker m;
    m.Quote("100.00", "100.00");  // locked
    m.Quote("100.01", "100.00");  // crossed
    m.Quote("0", "1");            // no bid
    m.strategy.OnQuote(m.context, QuoteOf("99.99", "100.01", "ETH/USDT"));
    types::Quote one_sided;
    one_sided.symbol = kSymbol;
    one_sided.bid = D("99.99");
    m.strategy.OnQuote(m.context, one_sided);
    EXPECT_TRUE(m.Orders().empty());
}

TEST(MarketMakerTest, DoesNothingWithoutSymbolInfo) {
    MarketMaker strategy(Params());
    struct NoInfo : FakeContext {
        types::Result<types::SymbolInfo> SymbolInfo(
            const types::Symbol&) override {
            return types::MakeError(types::ErrorCategory::kNotFound, "none");
        }
    } context;
    strategy.OnStart(context);
    strategy.OnQuote(context, QuoteOf("99.99", "100.01"));
    EXPECT_TRUE(context.venue.orders.empty());
}

TEST(MarketMakerTest, CancelsItsQuotesWhenStopped) {
    Maker m;
    m.Quote("99.99", "100.01");
    m.strategy.OnStop(m.context);
    EXPECT_EQ(m.context.venue.cancelled,
              (std::vector<std::string>{"order-1", "order-2"}));
}

// ---- Protection rules ----

using std::chrono::minutes;
using std::chrono::seconds;

// The orders that are market orders, in the order placed.
std::vector<types::OrderRequest> MarketOrders(const Maker& m) {
    std::vector<types::OrderRequest> out;
    for (const auto& order : m.Orders()) {
        if (order.type == types::OrderType::kMarket) out.push_back(order);
    }
    return out;
}

bool Quotes(const Maker& m, Side side, std::size_t after = 0) {
    for (std::size_t i = after; i < m.Orders().size(); ++i) {
        if (m.Orders()[i].type == types::OrderType::kLimit &&
            m.Orders()[i].side == side) {
            return true;
        }
    }
    return false;
}

TEST(MarketMakerProtectionTest, EveryRuleIsOffByDefault) {
    Maker m;
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1"));
    m.Quote("50.00", "50.02");  // a 50% fall from the fill at 100
    m.context.now += minutes(5);
    m.Quote("40.00", "40.02");
    EXPECT_TRUE(MarketOrders(m).empty());
    EXPECT_TRUE(Quotes(m, Side::kBuy));
}

TEST(MarketMakerProtectionTest, RejectsBadProtectionParameters) {
    for (auto change : std::vector<void (*)(MarketMakerParams&)>{
             [](MarketMakerParams& p) {
                 p.protection.stop_loss = true;
                 p.protection.stop_loss_bps = D("0");
             },
             [](MarketMakerParams& p) { p.protection.loss_cap = true; },
             [](MarketMakerParams& p) { p.protection.drawdown_cap = true; },
             [](MarketMakerParams& p) {
                 p.protection.spike_standdown = true;
                 p.protection.spike_5m_bps = D("0");
             },
             [](MarketMakerParams& p) {
                 p.protection.downtrend_filter = true;
                 p.protection.downtrend_bps = D("0");
             },
             [](MarketMakerParams& p) {
                 p.protection.momentum_filter = true;
                 p.protection.momentum_bps = D("-1");
             },
             [](MarketMakerParams& p) {
                 p.protection.cooldown = std::chrono::milliseconds(-1);
             }}) {
        auto p = Params();
        change(p);
        EXPECT_THROW(MarketMaker{p}, std::invalid_argument);
    }
}

TEST(MarketMakerProtectionTest, StopLossExitsAtMarketOnceAndPausesQuoting) {
    auto p = Params();
    p.protection.stop_loss = true;  // 40 bps
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));  // entry 100
    m.Quote("99.70", "99.72");  // 30 bps under: no stop yet
    EXPECT_TRUE(MarketOrders(m).empty());
    ASSERT_EQ(m.Orders().size(), 2u);

    m.Quote("99.59", "99.61");  // bid 41 bps under the entry
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].side, Side::kSell);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));
    EXPECT_EQ(m.context.venue.cancelled.size(), 2u);  // quotes pulled first

    const auto placed = m.Orders().size();
    m.Quote("99.50", "99.52");  // the exit's fill has not arrived
    EXPECT_EQ(m.Orders().size(), placed);

    // The fill arrives; the position is closed and quoting resumes.
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.5", "order-3"));
    m.Quote("99.50", "99.52");
    EXPECT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_GT(m.Orders().size(), placed);
}

TEST(MarketMakerProtectionTest, StopLossAveragesTheEntryAcrossFills) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));  // at 100
    auto dearer = FillOf(Side::kBuy, "0.5");
    dearer.price = D("102");  // average 101, a stop at 100.596
    m.strategy.OnFill(m.context, dearer);
    m.Quote("100.60", "100.62");
    EXPECT_TRUE(MarketOrders(m).empty());
    m.Quote("100.58", "100.60");
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("1"));
}

TEST(MarketMakerProtectionTest, StopLossBuysBackAPositionBelowTheStart) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.5"));  // short at 100
    m.Quote("100.40", "100.42");  // ask 42 bps over
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].side, Side::kBuy);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));
}

TEST(MarketMakerProtectionTest, StopLossNeverSellsTheStartingHolding) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);  // no fills: nothing beyond the start
    m.Quote("50.00", "50.02");
    EXPECT_TRUE(MarketOrders(m).empty());
}

TEST(MarketMakerProtectionTest, CooldownHoldsBothSidesAfterAStop) {
    auto p = Params();
    p.protection.stop_loss = true;
    p.protection.cooldown_after_stop = true;
    p.protection.cooldown = std::chrono::milliseconds(60000);
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
    m.Quote("99.59", "99.61");  // stop
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.5", "order-1"));
    const auto placed = m.Orders().size();

    m.context.now += seconds(30);
    m.Quote("99.59", "99.61");
    EXPECT_EQ(m.Orders().size(), placed);

    m.context.now += seconds(31);
    m.Quote("99.59", "99.61");
    EXPECT_GT(m.Orders().size(), placed);
}

TEST(MarketMakerProtectionTest, NoCooldownUnlessItsRuleIsOn) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
    m.Quote("99.59", "99.61");
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.5", "order-1"));
    const auto placed = m.Orders().size();
    m.Quote("99.59", "99.61");
    EXPECT_GT(m.Orders().size(), placed);
}

TEST(MarketMakerProtectionTest, LossCapHaltsAndFlattensForGood) {
    auto p = Params();
    p.protection.loss_cap = true;
    p.protection.loss_cap_amount = D("1");
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1"));  // -100 cash
    m.Quote("99.20", "99.22");  // P&L about -0.79: still quoting
    EXPECT_TRUE(MarketOrders(m).empty());

    m.Quote("98.98", "99.00");  // mid 98.99: -1.01
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].side, Side::kSell);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("1"));

    m.strategy.OnFill(m.context, FillOf(Side::kSell, "1", "order-3"));
    const auto placed = m.Orders().size();
    m.context.now += minutes(60);
    m.Quote("110.00", "110.02");  // recovered, but the halt is permanent
    EXPECT_EQ(m.Orders().size(), placed);
}

MarketMakerParams LossCapped(const char* amount) {
    auto p = Params();
    p.protection.loss_cap = true;
    p.protection.loss_cap_amount = D(amount);
    return p;
}

TEST(MarketMakerProtectionTest, KeepsStateOnlyForRulesWithState) {
    EXPECT_FALSE(MarketMaker(Params()).Needs().state);
    EXPECT_TRUE(MarketMaker(LossCapped("1")).Needs().state);
    auto p = Params();
    p.protection.stop_loss = true;  // stateless on its own
    EXPECT_FALSE(MarketMaker(p).Needs().state);
    p.protection.cooldown_after_stop = true;
    EXPECT_TRUE(MarketMaker(p).Needs().state);
}

TEST(MarketMakerProtectionTest, AHaltSurvivesARestart) {
    MemoryStore store;
    {
        Maker m("1", LossCapped("1"), &store);
        m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1"));
        m.Quote("98.98", "99.00");  // -1.01: halted
        ASSERT_EQ(MarketOrders(m).size(), 1u);
        // The exit (the first order) fills before the run stops.
        m.strategy.OnFill(m.context, FillOf(Side::kSell, "1", "order-1"));
        m.strategy.OnStop(m.context);
    }
    ASSERT_EQ(store.values.count("market_maker/ZEC/USDT"), 1u);
    Maker again("1", LossCapped("1"), &store);
    again.Quote("110.00", "110.02");
    EXPECT_TRUE(again.Orders().empty());  // still halted, nothing to exit
}

TEST(MarketMakerProtectionTest, TheLossCapCountsEarlierRuns) {
    MemoryStore store;
    store.values["market_maker/ZEC/USDT"] =
        R"({"halted":false,"pnl":"-0.6","peak":"0","stand_until_ms":0,)"
        R"("cooldown_until_ms":0})";
    Maker m("1", LossCapped("1"), &store);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1"));  // -100 cash
    // Mid 99.50: -0.50 this run, -1.10 with the earlier -0.6: halted.
    m.Quote("99.49", "99.51");
    EXPECT_EQ(MarketOrders(m).size(), 1u);
    // Saved at once, with the P&L it was halted at.
    auto saved = util::ParseJson(store.values["market_maker/ZEC/USDT"]);
    ASSERT_OK(saved);
    EXPECT_TRUE((*saved)["halted"].get<bool>());
    EXPECT_EQ(*util::JsonDecimal((*saved)["pnl"]), D("-1.1"));
}

TEST(MarketMakerProtectionTest, APositionLeftByTheLastRunIsTakenBackOn) {
    // The last run held 0.5 beyond its start, entered at 99, marked at 100
    // in its P&L of -0.8. Holding 1 now, the start is 0.5.
    MemoryStore store;
    store.values["market_maker/ZEC/USDT"] =
        R"({"halted":false,"pnl":"-0.8","peak":"0","stand_until_ms":0,)"
        R"("cooldown_until_ms":0,"position":"0.5","entry":"99","mark":"100"})";
    Maker m("1", LossCapped("1"), &store);
    // Only that position is the maker's own for the risk gate, not the
    // starting holding.
    EXPECT_EQ(
        m.strategy.AdoptedPositions(),
        (std::map<types::Symbol, types::Decimal>{{"ZEC/USDT", D("0.5")}}));
    // Mid 99.50: the carried position lost 0.25 since its mark, so -1.05:
    // halted, and it sells the 0.5 it took on, not the starting holding.
    m.Quote("99.49", "99.51");
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].side, Side::kSell);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));
}

TEST(MarketMakerProtectionTest, AResumeThatStopsBeforeAnyQuoteKeepsTheMark) {
    // Resumed with a position, then stopped before a quote came: the mark
    // saved is the one resumed, not zero, so a second resume books no
    // profit out of the position's whole value.
    MemoryStore store;
    store.values["market_maker/ZEC/USDT"] =
        R"({"halted":false,"pnl":"-0.8","peak":"0","stand_until_ms":0,)"
        R"("cooldown_until_ms":0,"position":"0.5","entry":"99","mark":"100"})";
    {
        Maker m("1", LossCapped("1"), &store);
        m.strategy.OnStop(m.context);
    }
    auto saved = util::ParseJson(store.values["market_maker/ZEC/USDT"]);
    ASSERT_OK(saved);
    EXPECT_EQ(*util::JsonDecimal((*saved)["mark"]), D("100"));
    EXPECT_EQ(*util::JsonDecimal((*saved)["pnl"]), D("-0.8"));
    // And a resume measures from it: mid 99.50 is -1.05, halted.
    Maker again("1", LossCapped("1"), &store);
    again.Quote("99.49", "99.51");
    EXPECT_EQ(MarketOrders(again).size(), 1u);
}

TEST(MarketMakerProtectionTest, AHaltedMakerExitsThePositionItWasLeftWith) {
    // Halted before the exit filled: the restart exits it.
    MemoryStore store;
    store.values["market_maker/ZEC/USDT"] =
        R"({"halted":true,"pnl":"-2","peak":"0","stand_until_ms":0,)"
        R"("cooldown_until_ms":0,"position":"0.5","entry":"99","mark":"98"})";
    Maker m("1", LossCapped("1"), &store);
    m.Quote("97.99", "98.01");
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));
    EXPECT_EQ(m.Orders().size(), 1u);  // and no quotes
}

TEST(MarketMakerProtectionTest, OnlyWhatIsStillHeldIsTakenBackOn) {
    // The last run held 1.5 beyond its start, but only 1 is held now.
    MemoryStore store;
    store.values["market_maker/ZEC/USDT"] =
        R"({"halted":true,"pnl":"-2","peak":"0","stand_until_ms":0,)"
        R"("cooldown_until_ms":0,"position":"1.5","entry":"99","mark":"98"})";
    Maker m("1", LossCapped("1"), &store);
    m.Quote("97.99", "98.01");
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("1"));
}

TEST(MarketMakerProtectionTest, AFailedSaveIsRetriedAfterAPause) {
    MemoryStore store;
    store.fail_save = true;
    Maker m("1", LossCapped("5"), &store);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(store.saves, 1);
    m.Quote("99.99", "100.01");  // not on every quote
    EXPECT_EQ(store.saves, 1);
    m.context.now += std::chrono::seconds(10);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(store.saves, 2);
    EXPECT_EQ(m.Orders().size(), 2u);  // quoting meanwhile
}

TEST(MarketMakerProtectionTest, ResetStateStartsAfresh) {
    MemoryStore store;
    store.values["market_maker/ZEC/USDT"] =
        R"({"halted":true,"pnl":"-5","peak":"0","stand_until_ms":0,)"
        R"("cooldown_until_ms":0})";
    auto p = LossCapped("1");
    p.protection.reset_state = true;
    Maker m("1", p, &store);
    EXPECT_TRUE(store.values.empty());
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders().size(), 2u);  // quoting again
}

TEST(MarketMakerProtectionTest, AStateItCannotReadStopsItQuoting) {
    MemoryStore broken;
    broken.values["market_maker/ZEC/USDT"] = "not json";
    Maker m("1", LossCapped("1"), &broken);
    m.Quote("99.99", "100.01");
    EXPECT_TRUE(m.Orders().empty());
    // A position with no price to value it at.
    MemoryStore unpriced;
    unpriced.values["market_maker/ZEC/USDT"] =
        R"({"halted":false,"pnl":"0","peak":"0","stand_until_ms":0,)"
        R"("cooldown_until_ms":0,"position":"0.5","entry":"0","mark":"0"})";
    Maker u("1", LossCapped("1"), &unpriced);
    u.Quote("99.99", "100.01");
    EXPECT_TRUE(u.Orders().empty());
    MemoryStore down;
    down.fail_load = true;
    Maker n("1", LossCapped("1"), &down);
    n.Quote("99.99", "100.01");
    EXPECT_TRUE(n.Orders().empty());
}

TEST(MarketMakerProtectionTest,
     SavesAFillWithTheNextQuoteAndOtherwiseEveryMinute) {
    MemoryStore store;
    Maker m("1", LossCapped("5"), &store);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(store.saves, 1);  // the first
    m.Quote("99.99", "100.01");
    EXPECT_EQ(store.saves, 1);  // nothing new, under a minute
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5", "order-1"));
    m.Quote("99.99", "100.01");
    EXPECT_EQ(store.saves, 2);  // the fill
    m.context.now += std::chrono::seconds(61);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(store.saves, 3);  // a minute on
}

TEST(MarketMakerProtectionTest, LossCapCountsFees) {
    auto p = Params();
    p.protection.loss_cap = true;
    p.protection.loss_cap_amount = D("1");
    Maker m("1", p);
    auto fill = FillOf(Side::kBuy, "1");
    fill.fee = D("0.5");
    fill.fee_asset = "USDT";
    m.strategy.OnFill(m.context, fill);
    m.Quote("99.40", "99.42");  // -0.59 on the price, -1.09 with the fee
    EXPECT_EQ(MarketOrders(m).size(), 1u);
}

TEST(MarketMakerProtectionTest, DrawdownCapMeasuresFromThePeak) {
    auto p = Params();
    p.protection.drawdown_cap = true;
    p.protection.drawdown_cap_amount = D("1");
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1"));
    m.Quote("100.99", "101.01");  // +1.00: the peak
    m.Quote("100.20", "100.22");  // 0.79 off the peak
    EXPECT_TRUE(MarketOrders(m).empty());
    m.Quote("99.98", "100.00");  // 1.01 off the peak, though still ahead of 0
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].side, Side::kSell);
}

TEST(MarketMakerProtectionTest, SpikeStandsDownThenResumes) {
    auto p = Params();
    p.protection.spike_standdown = true;  // 50 bps in 3 minutes
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);

    m.context.now += seconds(200);
    m.Quote("100.59", "100.61");  // 60 bps in 200 s
    EXPECT_EQ(m.context.venue.cancelled.size(), 2u);
    EXPECT_EQ(m.Orders().size(), 2u);

    m.context.now += minutes(10);
    m.Quote("100.59", "100.61");  // inside the 15 minutes
    EXPECT_EQ(m.Orders().size(), 2u);

    m.context.now += minutes(6);
    m.Quote("100.59", "100.61");
    EXPECT_GT(m.Orders().size(), 2u);
}

TEST(MarketMakerProtectionTest, SpikeNeedsEnoughHistoryToCount) {
    auto p = Params();
    p.protection.spike_standdown = true;
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    m.context.now += seconds(10);  // nothing 3 minutes old to compare with
    m.Quote("102.99", "103.01");
    EXPECT_EQ(m.Orders().size(), 4u);  // requoted, not stood down
}

TEST(MarketMakerProtectionTest, DowntrendFilterPullsOnlyTheBid) {
    auto p = Params();
    p.protection.downtrend_filter = true;  // 30 bps in 15 minutes
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);

    m.context.now += seconds(901);
    m.Quote("99.59", "99.61");  // 40 bps down
    EXPECT_EQ(m.context.venue.cancelled.front(), "order-1");
    EXPECT_FALSE(Quotes(m, Side::kBuy, 2));
    EXPECT_TRUE(Quotes(m, Side::kSell, 2));
}

TEST(MarketMakerProtectionTest, MomentumFilterBlocksBidsOnAFallOnly) {
    auto p = Params();
    p.protection.momentum_filter = true;
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    m.context.now += seconds(181);
    m.Quote("99.89", "99.91");  // down over 3 minutes
    EXPECT_FALSE(Quotes(m, Side::kBuy, 2));

    m.context.now += seconds(181);
    m.Quote("99.99", "100.01");  // up over 3 minutes
    EXPECT_TRUE(Quotes(m, Side::kBuy, 2));
}

TEST(MarketMakerProtectionTest, ExitIsRetriedWhenTheVenueRefusesIt) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
    m.Quote("99.50", "99.52");
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    // The order closes without filling, so the next quote tries again.
    m.strategy.OnOrderUpdate(m.context,
                             StatusOf("order-1", OrderState::kRejected));
    m.Quote("99.50", "99.52");
    EXPECT_EQ(MarketOrders(m).size(), 2u);
}

TEST(MarketMakerProtectionTest, DoesNotExitWhileACancelIsUnsettled) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.Quote("99.99", "100.01");
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));  // at 100
    m.context.venue.outcome = CancelOutcome::kAlreadyFilled;
    m.Quote("99.50", "99.52");
    EXPECT_TRUE(MarketOrders(m).empty());
}

TEST(MarketMakerTest, PullsRestingQuotesOnACrossedLockedOrOneSidedBook) {
    types::Quote missing_ask;
    missing_ask.symbol = kSymbol;
    missing_ask.bid = D("99.99");

    types::Quote missing_bid;
    missing_bid.symbol = kSymbol;
    missing_bid.ask = D("100.01");

    for (const auto& bad : {QuoteOf("100.00", "100.00"),  // locked
                            QuoteOf("100.01", "100.00"),  // crossed
                            QuoteOf("0", "100.01"),       // zero bid
                            missing_ask, missing_bid}) {  // one-sided
        Maker m;
        m.Quote("99.99", "100.01");
        ASSERT_EQ(m.Orders().size(), 2u);

        m.strategy.OnQuote(m.context, bad);
        EXPECT_EQ(m.context.venue.cancelled,
                  (std::vector<std::string>{"order-1", "order-2"}));
        EXPECT_EQ(m.Orders().size(), 2u);  // nothing new placed

        // Further bad quotes do not cancel again.
        m.strategy.OnQuote(m.context, bad);
        EXPECT_EQ(m.context.venue.cancelled.size(), 2u);

        // Once the book is quotable again, both sides come back.
        m.Quote("99.99", "100.01");
        EXPECT_EQ(m.Orders().size(), 4u);
    }
}

TEST(MarketMakerProtectionTest,
     LossCapHaltsAndExitsOnAnUnquotableBookUsingTheLastGoodMid) {
    MemoryStore store;
    Maker m("1", LossCapped("1"), &store);
    m.Quote("99.19", "99.21");  // mid 99.20, quotes order-1 and order-2
    ASSERT_EQ(m.Orders().size(), 2u);

    // A buy at 100 plus a 0.30 USDT fee puts P&L at -1.10 on the 99.20 mid;
    // the next quote is crossed, yet quotes are pulled, the cap halts, state
    // is saved, and the position is exited at market.
    auto fill = FillOf(Side::kBuy, "1");
    fill.fee = D("0.3");
    fill.fee_asset = "USDT";
    m.strategy.OnFill(m.context, fill);
    m.Quote("99.25", "99.20");  // crossed
    EXPECT_EQ(m.context.venue.cancelled,
              (std::vector<std::string>{"order-1", "order-2"}));
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].side, Side::kSell);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("1"));
    auto saved = util::ParseJson(store.values["market_maker/ZEC/USDT"]);
    ASSERT_OK(saved);
    EXPECT_TRUE((*saved)["halted"].get<bool>());
}

TEST(MarketMakerProtectionTest,
     StopLossExitsOnAnUnquotableBookUsingTheLastGoodMid) {
    auto p = Params();
    p.protection.stop_loss = true;  // 40 bps
    Maker m("1", p);
    m.Quote("99.49", "99.51");  // last good mid 99.50; order-1 and order-2 rest
    ASSERT_EQ(m.Orders().size(), 2u);

    // A fill at 100 arrives (50 bps above 99.50) and the book goes one-sided:
    // resting quotes are pulled once and the stop loss exits at market.
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
    types::Quote one_sided;
    one_sided.symbol = kSymbol;
    one_sided.ask = D("99.51");
    m.strategy.OnQuote(m.context, one_sided);
    EXPECT_EQ(m.context.venue.cancelled,
              (std::vector<std::string>{"order-1", "order-2"}));
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].side, Side::kSell);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));

    // And on a bid-only book, a fresh drop of the live bid triggers stop_loss
    // even when the last good mid was still above the stop.
    Maker bid_only("1", p);
    bid_only.Quote("99.99", "100.01");  // last good mid 100.00
    bid_only.strategy.OnFill(bid_only.context, FillOf(Side::kBuy, "0.5"));
    types::Quote dropped_bid;
    dropped_bid.symbol = kSymbol;
    dropped_bid.bid = D("99.50");
    bid_only.strategy.OnQuote(bid_only.context, dropped_bid);
    ASSERT_EQ(MarketOrders(bid_only).size(), 1u);
    EXPECT_EQ(MarketOrders(bid_only)[0].side, Side::kSell);
}

TEST(MarketMakerProtectionTest,
     UnquotableBookWithFailedCancelDoesNotDoubleCancelInOneQuote) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.Quote("99.49", "99.51");
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
    m.context.venue.outcome =
        types::MakeError(types::ErrorCategory::kNetwork, "down");
    m.Quote("99.55", "99.50");  // crossed, and cancels fail
    EXPECT_EQ(m.context.venue.cancelled,
              (std::vector<std::string>{"order-1", "order-2"}));
    EXPECT_TRUE(MarketOrders(m).empty());
}

TEST(MarketMakerProtectionTest,
     UnquotableBookBeforeAnyGoodMidDoesNotMarkPositionAtZero) {
    Maker m("1", LossCapped("1"));
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1"));  // -100 cash
    m.Quote("100.05", "100.00");  // crossed before any good mid was seen
    EXPECT_TRUE(MarketOrders(m).empty());
    // A good quote at 100 shows 0 P&L: not halted, quotes both sides.
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.Orders().size(), 2u);
}

TEST(MarketMakerProtectionTest,
     SpikeStanddownFiresOnAnUnquotableBookWithoutPushingStaleMids) {
    auto p = Params();
    p.protection.spike_standdown = true;  // 50 bps in 3m
    Maker m("1", p);
    m.Quote("99.99", "100.01");  // t=0, mid 100
    m.context.now += seconds(100);
    m.Quote("99.39", "99.41");  // t=100s, mid 99.40 (-60 bps, <3m of history)
    const auto before = m.Orders().size();

    // At t=181s the 3m window covers t=0, and the book is locked: Protect runs
    // on the 99.40 mid and triggers the 15m stand-down.
    m.context.now += seconds(81);
    m.Quote("99.40", "99.40");
    m.context.now += seconds(1);
    m.Quote("99.39", "99.41");  // book heals, but stand-down holds quotes off
    EXPECT_EQ(m.Orders().size(), before);
}

TEST(MarketMakerProtectionTest,
     AnExitReportedFilledAtOnceWhoseFillNeverArrivesIsBookedAndUnpauses) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));  // at 100
    m.context.venue.ack_state = OrderState::kFilled;
    m.Quote("99.50", "99.52");  // order-1: market sell 0.5, acked kFilled
    m.context.venue.ack_state = OrderState::kNew;
    ASSERT_EQ(MarketOrders(m).size(), 1u);

    types::OrderStatus status = StatusOf("order-1", OrderState::kFilled);
    status.side = Side::kSell;
    status.filled_quantity = D("0.5");
    status.average_fill_price = D("99.50");
    m.context.venue.order_states["order-1"] = status;

    // Checked with GetOrder after 1m; still paused while waiting out the
    // runner's fill horizon.
    m.context.now += seconds(61);
    m.Quote("99.50", "99.52");
    EXPECT_EQ(m.context.venue.get_order_calls, 1);
    EXPECT_EQ(m.Orders().size(), 1u);

    // Past 11m, the missing exit fill is booked unseen, mExit clears, and
    // quoting resumes; a late duplicate OnFill is skipped.
    m.context.now += minutes(11);
    m.Quote("99.50", "99.52");
    EXPECT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(m.Orders().size(), 3u);  // bid and ask back in place

    auto late = FillOf(Side::kSell, "0.5", "order-1");
    late.price = D("99.50");
    m.strategy.OnFill(m.context, late);
    m.context.now += seconds(1);
    m.Quote("99.00", "99.02");  // flat, not -0.5 short: no buy-back stop
    EXPECT_EQ(MarketOrders(m).size(), 1u);
}

TEST(MarketMakerProtectionTest,
     AnExitClosedFilledViaOrderUpdateWhoseFillNeverArrivesIsBooked) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
    m.Quote("99.50", "99.52");  // order-1: acked kNew
    ASSERT_EQ(MarketOrders(m).size(), 1u);

    types::OrderStatus status = StatusOf("order-1", OrderState::kFilled);
    status.side = Side::kSell;
    status.filled_quantity = D("0.5");
    status.average_fill_price = D("99.50");
    m.context.venue.order_states["order-1"] = status;
    m.strategy.OnOrderUpdate(m.context, status);  // closed filled, no OnFill

    m.context.now += minutes(12);
    m.Quote("99.50", "99.52");
    EXPECT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(m.Orders().size(), 3u);  // unpaused once booked
}

TEST(MarketMakerProtectionTest,
     AnExitActiveAtAckWhoseOrderUpdateNeverArrivesIsReconciled) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
    m.Quote("99.50", "99.52");  // order-1: acked kNew, then Runner forgets it
    ASSERT_EQ(MarketOrders(m).size(), 1u);

    // Case 1: GetOrder finds order-1 closed unfilled -> cleared at 1m and
    // retried on the same quote (order-2).
    m.context.venue.order_states["order-1"] =
        StatusOf("order-1", OrderState::kExpired);
    m.context.now += seconds(61);
    m.Quote("99.50", "99.52");
    ASSERT_EQ(MarketOrders(m).size(), 2u);

    // Case 2: order-2 actually filled on the venue, still with no OnOrderUpdate
    // or OnFill -> discovered at +1m and booked at +11m.
    types::OrderStatus filled = StatusOf("order-2", OrderState::kFilled);
    filled.side = Side::kSell;
    filled.filled_quantity = D("0.5");
    filled.average_fill_price = D("99.50");
    m.context.venue.order_states["order-2"] = filled;
    m.context.now += seconds(61);
    m.Quote("99.50", "99.52");
    EXPECT_EQ(MarketOrders(m).size(), 2u);
    m.context.now += minutes(11);
    m.Quote("99.50", "99.52");
    EXPECT_EQ(MarketOrders(m).size(), 2u);
    EXPECT_GT(m.Orders().size(), 2u);  // quoting again
}

TEST(MarketMakerProtectionTest,
     APartiallyFilledExpiredExitExitsOnlyTheRemainderAtOnce) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
    m.Quote("99.50", "99.52");  // order-1: sell 0.5
    ASSERT_EQ(MarketOrders(m).size(), 1u);

    // 0.3 filled before the rest expired, and OnOrderUpdate arrives ahead of
    // OnFill: the 0.3 stays in mUnconfirmed so the next quote immediately
    // exits only the remaining 0.2 instead of leaving it bare or selling 0.5.
    types::OrderStatus part = StatusOf("order-1", OrderState::kExpired);
    part.side = Side::kSell;
    part.filled_quantity = D("0.3");
    part.average_fill_price = D("99.50");
    m.strategy.OnOrderUpdate(m.context, part);
    m.Quote("99.50", "99.52");
    ASSERT_EQ(MarketOrders(m).size(), 2u);
    EXPECT_EQ(MarketOrders(m)[1].quantity, D("0.2"));

    // Both fills land, bringing the position cleanly to flat.
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.3", "order-1"));
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.2", "order-2"));
    const auto before = m.Orders().size();
    m.Quote("99.50", "99.52");
    EXPECT_EQ(MarketOrders(m).size(), 2u);
    EXPECT_GT(m.Orders().size(), before);
}

TEST(MarketMakerProtectionTest,
     AnExitNotFoundOnTheVenueResyncsFromBalancesPastTheHorizon) {
    auto p = Params();
    p.protection.stop_loss = true;

    // Case 1: GetOrder keeps returning kNotFound and balances show the 0.5 is
    // still held (less tiny base-fee dust under min_order_size) -> clears the
    // lost exit at 11m without booking dust, and retries the 0.5 exit.
    Maker unsold("1", p);
    unsold.strategy.OnFill(unsold.context, FillOf(Side::kBuy, "0.5"));
    unsold.context.venue.balances = {{"ZEC", D("1.4995"), D("1.4995"), D("0")},
                                     {"USDT", D("1000"), D("1000"), D("0")}};
    unsold.Quote("99.50", "99.52");  // order-1: acked kNew, unknown to GetOrder
    ASSERT_EQ(MarketOrders(unsold).size(), 1u);
    unsold.context.now += minutes(12);
    unsold.Quote("99.50", "99.52");
    ASSERT_EQ(MarketOrders(unsold).size(), 2u);
    EXPECT_EQ(MarketOrders(unsold)[1].quantity, D("0.5"));

    // Case 2: GetOrder keeps returning kNotFound (even on an acked-kFilled
    // exit), but balances show only the starting 1.0 remains -> books the 0.5
    // exit fill unseen, clears mExit, and resumes quoting.
    Maker sold("1", p);
    sold.strategy.OnFill(sold.context, FillOf(Side::kBuy, "0.5"));
    sold.context.venue.ack_state = OrderState::kFilled;
    sold.Quote("99.50", "99.52");  // order-1: acked kFilled, GetOrder kNotFound
    sold.context.venue.ack_state = OrderState::kNew;
    sold.context.venue.balances = {{"ZEC", D("1"), D("1"), D("0")},
                                   {"USDT", D("1000"), D("1000"), D("0")}};
    sold.context.now += minutes(12);
    sold.Quote("99.50", "99.52");
    EXPECT_EQ(MarketOrders(sold).size(), 1u);  // not sold a second time
    EXPECT_EQ(sold.Orders().size(), 3u);       // bid and ask back in place
}

TEST(MarketMakerProtectionTest,
     ACancelRaceClearsOnceItsFillsCoverTheOrderWithoutAnOrderUpdate) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.Quote("99.99", "100.01");  // order-1 bid 0.5, order-2 ask 0.5
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));  // at 100
    m.context.venue.outcome = CancelOutcome::kAlreadyFilled;
    m.Quote("99.50", "99.52");  // both cancels race; no exit yet
    EXPECT_TRUE(MarketOrders(m).empty());

    // Both fills arrive, but Runner forgot the orders so OnOrderUpdate never
    // comes: the quotes clear from their fills alone, and the next quote exits
    // the remaining 0.5 (1 + 0.5 + 0.5 - 0.5 = 1.5, +0.5 above start).
    m.context.venue.outcome = CancelOutcome::kCancelled;
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5", "order-1"));
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.5", "order-2"));
    m.Quote("99.50", "99.52");
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].side, Side::kSell);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));
}

TEST(MarketMakerProtectionTest,
     ACancelRaceTimesOutAndUnblocksStopLossWhileKeepingUnconfirmedRoom) {
    auto p = Params();  // max_inventory 2, quantity 0.5
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.Quote("99.99", "100.01");  // order-1 bid 0.5 @ 99.90, order-2 ask 0.5
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));  // at 100

    // Only order-1's cancel loses to a fill; order-2 cancels cleanly.
    m.context.venue.outcomes["order-1"] = CancelOutcome::kAlreadyFilled;
    m.Quote("99.50", "99.52");  // t=0: order-1 enters cancel_raced
    m.context.venue.outcomes.clear();

    // order-1 gets neither OnOrderUpdate nor OnFill: still waiting at 59 s.
    m.context.now += seconds(59);
    m.Quote("99.50", "99.52");
    EXPECT_TRUE(MarketOrders(m).empty());

    // At 60 s, order-1's cancel_raced times out, unblocking the stop-loss exit.
    m.context.now += seconds(1);
    m.Quote("99.50", "99.52");
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].side, Side::kSell);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));

    // Settle the exit; order-1's 0.5 buy is still held in mUnconfirmed, so
    // buying 1.5 elsewhere fills the 2.0 room and blocks any further bid.
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.5", "order-3"));
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1.5"));
    const auto before = m.Orders().size();
    m.Quote("100.00", "100.02");
    EXPECT_FALSE(Quotes(m, Side::kBuy, before));
}

TEST(MarketMakerProtectionTest,
     ACancelRaceOnAnAskDoesNotDoubleSellIntoTheStartingHolding) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);             // starts with 1 ZEC
    m.Quote("99.99", "100.01");  // order-1 bid 0.5, order-2 ask 0.5
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));  // +0.5 at 100

    // order-2 (the ask) filled as we cancelled it, closing the +0.5 position,
    // while order-1 cancels cleanly; neither OnFill nor OnOrderUpdate arrives.
    m.context.venue.outcomes["order-2"] = CancelOutcome::kAlreadyFilled;
    m.Quote("99.50", "99.52");
    m.context.venue.outcomes.clear();

    // When order-2's cancel race times out at 60 s, its 0.5 sell is in
    // mUnconfirmed, so ExitPosition sees 0.5 - 0.5 = 0 left and does NOT sell
    // 0.5 out of the starting 1 ZEC holding.
    m.context.now += seconds(60);
    m.Quote("99.50", "99.52");
    EXPECT_TRUE(MarketOrders(m).empty());
}

// A quote fill the venue does not know (GetOrder answers kNotFound) is
// settled from the base balance past kBookUnseenAfter, not held for good.
TEST(MarketMakerTest,
     AFillTheVenueDoesNotKnowIsDroppedWhenTheBalanceIsUnmoved) {
    LostFill m;  // holds 0; order-1's 0.5 bid assumed filled
    m.After(std::chrono::minutes(10));
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1.5"));
    auto before = m.Orders().size();
    m.After(std::chrono::seconds(1));
    EXPECT_FALSE(Quotes(m, Side::kBuy, before));  // 1.5 + 0.5 held: full

    m.context.venue.balances = {{"ZEC", D("1.5"), D("1.5"), D("0")},
                                {"USDT", D("1000"), D("1000"), D("0")}};
    before = m.Orders().size();
    m.After(std::chrono::minutes(2));  // past 11 min: the 0.5 never happened
    ASSERT_TRUE(Quotes(m, Side::kBuy, before));
    EXPECT_EQ(m.Orders().back().side, Side::kBuy);
    EXPECT_EQ(m.Orders().back().quantity, D("0.5"));  // room 2 - 1.5
}

TEST(MarketMakerTest, AFillTheVenueDoesNotKnowIsBookedWhenTheBalanceShowsIt) {
    LostFill m;
    m.context.venue.balances = {{"ZEC", D("0.5"), D("0.5"), D("0")},
                                {"USDT", D("1000"), D("1000"), D("0")}};
    const auto before = m.Orders().size();
    m.After(std::chrono::minutes(12));
    // Booked: 0.5 held, so there is 0.5 to sell.
    ASSERT_TRUE(Quotes(m, Side::kSell, before));
    EXPECT_EQ(m.Orders().back().side, Side::kSell);
    EXPECT_EQ(m.Orders().back().quantity, D("0.5"));
    // A copy arriving late is skipped: 0.5 held, so a 1.5 buy fills the
    // 2.0 room and no bid follows.
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5", "order-1"));
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1.5"));
    const auto after = m.Orders().size();
    m.After(std::chrono::seconds(1));
    EXPECT_FALSE(Quotes(m, Side::kBuy, after));
}

TEST(MarketMakerTest, AFillTheVenueDoesNotKnowWaitsWhileBalancesCannotBeRead) {
    LostFill m;
    m.context.venue.fail_balances = true;
    m.After(std::chrono::minutes(20));
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1.5"));
    const auto before = m.Orders().size();
    m.After(std::chrono::seconds(1));
    EXPECT_FALSE(Quotes(m, Side::kBuy, before));  // the 0.5 is still held
}

// An exit whose lookup keeps failing for any reason but "unknown order" may
// still be working: it is not cleared from the balance, so no second exit.
TEST(MarketMakerProtectionTest,
     AnExitThatCannotBeLookedUpIsNotClearedOrRepeated) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
    m.context.venue.get_order_error = types::ErrorCategory::kTimeout;
    m.context.venue.balances = {{"ZEC", D("1.5"), D("1.5"), D("0")},
                                {"USDT", D("1000"), D("1000"), D("0")}};
    m.Quote("99.50", "99.52");  // order-1: the exit, acked kNew
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    for (int i = 0; i < 30; ++i) {
        m.context.now += minutes(1);
        m.Quote("99.50", "99.52");
    }
    EXPECT_EQ(MarketOrders(m).size(), 1u);  // still waiting on the first

    // Once the venue says it does not know it, the balance settles it.
    m.context.venue.get_order_error.reset();
    m.context.now += minutes(1);
    m.Quote("99.50", "99.52");
    ASSERT_EQ(MarketOrders(m).size(), 2u);
    EXPECT_EQ(MarketOrders(m)[1].quantity, D("0.5"));
}

// The case the cancel-race timeout is for: the runner forgot the order and
// its fill never comes. The balance then settles the assumed fill, so the
// stop-loss exit is not left short of the position for good.
TEST(MarketMakerProtectionTest,
     ATimedOutCancelRaceIsSettledFromTheBalanceIfTheVenueDoesNotKnowIt) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("1", p);
    m.Quote("99.99", "100.01");  // order-1 bid 0.5, order-2 ask 0.5
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));  // +0.5 at 100
    m.context.venue.outcomes["order-2"] = CancelOutcome::kAlreadyFilled;
    m.Quote("99.50", "99.52");  // the ask's cancel races a fill
    m.context.venue.outcomes.clear();
    m.context.now += seconds(60);
    m.Quote("99.50", "99.52");  // timed out: the 0.5 sell assumed
    EXPECT_TRUE(MarketOrders(m).empty());

    // The ask in fact never filled: the venue still holds 1.5.
    m.context.venue.balances = {{"ZEC", D("1.5"), D("1.5"), D("0")},
                                {"USDT", D("1000"), D("1000"), D("0")}};
    m.context.now += minutes(11);
    m.Quote("99.50", "99.52");  // the assumed sell is dropped
    m.Quote("99.50", "99.52");  // and the stop sells the whole 0.5
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));
}

TEST(MarketMakerTest, APartOfALostFillIsBookedWhenTheBalanceShowsOnlyThat) {
    Maker m("1");
    m.context.venue.ack_state = OrderState::kFilled;
    m.strategy.OnFill(m.context, FillOf(Side::kSell, "1"));  // hold 0
    m.Quote("99.99", "100.01");  // order-1: the bid, filled at once
    m.context.venue.ack_state = OrderState::kNew;
    // The venue shows 0.3 bought, not the 0.5 assumed: 0.3 is booked.
    m.context.venue.balances = {{"ZEC", D("0.3"), D("0.3"), D("0")},
                                {"USDT", D("1000"), D("1000"), D("0")}};
    m.context.now += minutes(12);
    const auto before = m.Orders().size();
    m.Quote("99.99", "100.01");
    m.Quote("99.99", "100.01");
    ASSERT_TRUE(Quotes(m, Side::kSell, before));
    EXPECT_EQ(m.Orders().back().side, Side::kSell);
    EXPECT_EQ(m.Orders().back().quantity, D("0.3"));
}

// Two bids filled at once and neither fill arrived; only the first really
// filled. The balance cannot say which, so neither is settled from it: the
// first's late fill is counted once and the second is then settled alone.
TEST(MarketMakerTest, ALostFillIsNotSettledFromTheBalanceBesideAnother) {
    Maker m("0");
    m.context.venue.ack_state = OrderState::kFilled;
    m.Quote("99.99", "100.01");  // order-1
    m.context.now += seconds(1);
    m.Quote("99.99", "100.01");  // order-2
    m.context.venue.ack_state = OrderState::kNew;
    m.context.venue.balances = {{"ZEC", D("0.5"), D("0.5"), D("0")},
                                {"USDT", D("1000"), D("1000"), D("0")}};
    for (int i = 0; i < 30; ++i) {  // GetOrder: kNotFound for both
        m.context.now += minutes(1);
        m.Quote("99.99", "100.01");
    }
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5", "order-1"));
    m.context.now += minutes(1);
    m.Quote("99.99", "100.01");  // order-2, now alone: dropped
    // Held 0.5, so after buying 1.0 more the resting 0.5 bid still fits
    // (counted twice, the first fill would leave no room and pull it).
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "1.0"));
    const auto cancels = m.context.venue.cancelled.size();
    m.context.now += seconds(1);
    m.Quote("99.99", "100.01");
    EXPECT_EQ(m.context.venue.cancelled.size(), cancels);
}

// A lost exit beside a lost bid that never filled either: the balance (still
// what is held) reads as the exit's sale if the bid is assumed filled, so
// neither is settled from it until the bid is; then the exit is cleared and
// the position sold again.
TEST(MarketMakerProtectionTest,
     ALostExitBesideALostBidIsNotSettledFromTheBalanceUntilTheBidIs) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("0", p);
    m.context.venue.ack_state = OrderState::kFilled;
    m.Quote("99.99", "100.01");  // order-1: the bid, filled at once
    m.context.venue.ack_state = OrderState::kNew;
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));  // +0.5 at 100
    m.Quote("99.50", "99.52");  // the stop: order-3 sells 0.5
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));
    m.context.venue.balances = {{"ZEC", D("0.5"), D("0.5"), D("0")},
                                {"USDT", D("1000"), D("1000"), D("0")}};
    const auto before = m.Orders().size();
    for (int i = 0; i < 20; ++i) {  // GetOrder: kNotFound for both
        m.context.now += minutes(1);
        m.Quote("99.50", "99.52");
    }
    // Still exiting: not booked as sold (which would leave it flat and
    // quoting) and not sold a second time.
    EXPECT_EQ(m.Orders().size(), before);

    // The venue answers for the bid: it never filled. The exit is then
    // settled alone, the balance shows it unsold, and the stop sells again.
    types::OrderStatus bid = StatusOf("order-1", OrderState::kCancelled);
    bid.side = Side::kBuy;
    m.context.venue.order_states["order-1"] = bid;
    for (int i = 0; i < 3; ++i) {
        m.context.now += minutes(1);
        m.Quote("99.50", "99.52");
    }
    ASSERT_EQ(MarketOrders(m).size(), 2u);
    EXPECT_EQ(MarketOrders(m)[1].quantity, D("0.5"));
}

// The same pair, both unknown to the venue for good: past 30 minutes the
// exit is settled against what is held alone, so the stop can sell again
// rather than wait forever.
TEST(MarketMakerProtectionTest,
     ALostExitBesideALostBidIsSettledAgainstWhatIsHeldAfterHalfAnHour) {
    auto p = Params();
    p.protection.stop_loss = true;
    Maker m("0", p);
    m.context.venue.ack_state = OrderState::kFilled;
    m.Quote("99.99", "100.01");  // order-1: the bid, filled at once
    m.context.venue.ack_state = OrderState::kNew;
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
    m.Quote("99.50", "99.52");  // the stop's exit
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    m.context.venue.balances = {{"ZEC", D("0.5"), D("0.5"), D("0")},
                                {"USDT", D("1000"), D("1000"), D("0")}};
    for (int i = 0; i < 29; ++i) {
        m.context.now += minutes(1);
        m.Quote("99.50", "99.52");  // one a minute: the bid's entry is due
                                    // each time, and the exit still gets
                                    // its lookup
    }
    EXPECT_EQ(MarketOrders(m).size(), 1u);  // held off
    for (int i = 0; i < 3; ++i) {
        m.context.now += minutes(1);
        m.Quote("99.50", "99.52");  // one a minute: the bid's entry is due
                                    // each time, and the exit still gets
                                    // its lookup
    }
    ASSERT_EQ(MarketOrders(m).size(), 2u);  // 0.5 still held: sold again
    EXPECT_EQ(MarketOrders(m)[1].quantity, D("0.5"));
}

// #49: Several due unconfirmed orders are checked on one quote (not blocked
// behind the first), while a larger burst caps GetOrder calls at 4 per quote
// and rotates never-checked / oldest-checked orders across quotes within a
// minute.
TEST(MarketMakerTest,
     DueUnconfirmedOrdersAreCheckedInCappedBatchesAndRotateWithinAMinute) {
    // 1. Three due orders checked on a single quote: order-1 is unknown
    // (kNotFound), order-2 cancelled unfilled, and order-3 filled 0.2 instead
    // of 0.5 -> order-2 and order-3 reconcile immediately on that quote.
    {
        auto p = Params();
        p.levels = 3;
        p.max_inventory = D("1.5");
        Maker m("0", p);
        m.context.venue.ack_state = OrderState::kFilled;
        m.Quote("99.99", "100.01");  // order-1, order-2, order-3 (1.5 held)
        m.context.venue.ack_state = OrderState::kNew;
        ASSERT_EQ(m.Orders().size(), 3u);

        types::OrderStatus o2 = StatusOf("order-2", OrderState::kCancelled);
        o2.side = Side::kBuy;
        m.context.venue.order_states["order-2"] = o2;
        types::OrderStatus o3 = StatusOf("order-3", OrderState::kFilled);
        o3.side = Side::kBuy;
        o3.filled_quantity = D("0.2");
        o3.average_fill_price = D("99.80");
        m.context.venue.order_states["order-3"] = o3;

        m.context.now += seconds(61);
        const auto before = m.Orders().size();
        m.Quote("99.99", "100.01");
        EXPECT_EQ(
            m.context.venue.checked_orders,
            (std::vector<std::string>{"order-1", "order-2", "order-3"}));
        // Only 0.5 + 0.2 = 0.7 remains reserved (0.8 buy room left), so two
        // bids (0.5 and 0.3) are placed on that same quote.
        ASSERT_EQ(m.Orders().size() - before, 2u);
        EXPECT_EQ(m.Orders()[before].quantity, D("0.5"));
        EXPECT_EQ(m.Orders()[before + 1].quantity, D("0.3"));
    }

    // 2. Six due orders cap at 4 GetOrder calls on Quote 1, rotate the
    // remaining 2 never-checked orders on Quote 2 one second later, throttle
    // all 6 until a minute has passed, and sort oldest-checked first.
    {
        auto p = Params();
        p.levels = 6;
        p.max_inventory = D("3");
        Maker m("0", p);
        m.context.venue.ack_state = OrderState::kFilled;
        m.Quote("99.99", "100.01");  // order-1 .. order-6 (all 3.0 room held)
        m.context.venue.ack_state = OrderState::kNew;
        ASSERT_EQ(m.Orders().size(), 6u);

        m.context.now += seconds(61);
        m.Quote("99.99", "100.01");
        EXPECT_EQ(m.context.venue.checked_orders,
                  (std::vector<std::string>{"order-1", "order-2", "order-3",
                                            "order-4"}));

        m.context.venue.checked_orders.clear();
        m.context.now += seconds(1);  // t = 62 s: order-5 and order-6 due
        m.Quote("99.99", "100.01");
        EXPECT_EQ(m.context.venue.checked_orders,
                  (std::vector<std::string>{"order-5", "order-6"}));

        m.context.venue.checked_orders.clear();
        m.context.now += seconds(1);  // t = 63 s: all 6 throttled (< 60 s)
        m.Quote("99.99", "100.01");
        EXPECT_TRUE(m.context.venue.checked_orders.empty());

        // Advance to t = 121 s: order-1..4 due (checked at 61 s), order-5..6
        // still 1 s shy of 60 s (checked at 62 s).
        m.context.now += seconds(58);
        m.Quote("99.99", "100.01");
        EXPECT_EQ(m.context.venue.checked_orders,
                  (std::vector<std::string>{"order-1", "order-2", "order-3",
                                            "order-4"}));

        // Silence until t = 200 s: all 6 due again, with order-5..6 oldest
        // (checked at 62 s vs 121 s), so order-5..6 go ahead of order-1..2.
        m.context.venue.checked_orders.clear();
        m.context.now += seconds(79);
        m.Quote("99.99", "100.01");
        EXPECT_EQ(m.context.venue.checked_orders,
                  (std::vector<std::string>{"order-5", "order-6", "order-1",
                                            "order-2"}));

        m.context.venue.checked_orders.clear();
        m.context.now += seconds(1);
        m.Quote("99.99", "100.01");
        EXPECT_EQ(m.context.venue.checked_orders,
                  (std::vector<std::string>{"order-3", "order-4"}));
    }
}

// Helper for #48: starts with 1 ZEC, buys 1 ZEC (mInventory = 2, Position =
// +1 @ 100), has a 0.5 ask quote closed kFilled with no OnFill and GetOrder
// answering kNotFound, then triggers stop_loss to send a 0.5 market sell exit
// whose GetOrder also answers kNotFound.
struct LostExitAndSameSideAsk : Maker {
    explicit LostExitAndSameSideAsk(
        OrderState exit_ack_state = OrderState::kNew)
        : Maker("1", [] {
              auto p = Params();
              p.protection.stop_loss = true;
              return p;
          }()) {
        strategy.OnFill(context, FillOf(Side::kBuy, "1", "setup-buy"));
        Quote("99.99", "100.01");  // order-1 bid 0.5, order-2 ask 0.5
        types::OrderStatus ask_filled =
            StatusOf("order-2", OrderState::kFilled);
        ask_filled.side = Side::kSell;
        ask_filled.filled_quantity = D("0.5");
        ask_filled.average_fill_price = D("100.10");
        strategy.OnOrderUpdate(context, ask_filled);

        context.now += seconds(5);
        context.venue.ack_state = exit_ack_state;
        Quote("99.50", "99.52");  // pulls order-1, exits remaining 0.5: order-3
        context.venue.ack_state = OrderState::kNew;
    }

    types::Decimal Held() const {
        return strategy.HeldPositions()->at(kSymbol);
    }
};

TEST(MarketMakerProtectionTest,
     LostExitAndLostSameSideQuoteSettleFromBalanceWithoutDoubleCount) {
    // 1. Ambiguous 1.5 balance (either the 0.5 ask quote or the 0.5 exit
    // filled): holds off until 30 min, settles inventory to 1.5, re-exits the
    // remaining +0.5 position at once, and skips a late OnFill on either order.
    for (const auto exit_ack : {OrderState::kNew, OrderState::kFilled}) {
        for (const char* late_id : {"order-2", "order-3"}) {
            LostExitAndSameSideAsk m(exit_ack);
            ASSERT_EQ(MarketOrders(m).size(), 1u);
            EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));
            m.context.venue.balances = {
                {"ZEC", D("1.5"), D("1.5"), D("0")},
                {"USDT", D("1000"), D("1000"), D("0")}};

            for (int i = 0; i < 29; ++i) {
                m.context.now += minutes(1);
                m.Quote("99.50", "99.52");
            }
            EXPECT_EQ(MarketOrders(m).size(), 1u);
            EXPECT_EQ(m.Held(), D("2"));

            m.context.now += minutes(2);
            m.Quote("99.50", "99.52");
            EXPECT_EQ(m.Held(), D("1.5"));
            ASSERT_EQ(MarketOrders(m).size(), 2u);
            EXPECT_EQ(MarketOrders(m)[1].quantity, D("0.5"));

            // Late OnFill for the quote or the exit is skipped, not double
            // counted!
            types::Fill late = FillOf(Side::kSell, "0.5", late_id);
            late.price = D("100.10");
            m.strategy.OnFill(m.context, late);
            EXPECT_EQ(m.Held(), D("1.5"));

            // Replacement exit order-4 fills -> ends flat at venue's 1.0.
            m.context.venue.balances[0].total = D("1");
            m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.5", "order-4"));
            EXPECT_EQ(m.Held(), D("1"));
            EXPECT_FALSE(m.strategy.BusyWithOrders());
        }
    }

    // 2. Both filled (balance 1.0) and neither filled (balance 2.0), plus
    // combined delta > remaining_exit (balance 1.2 while an opposite-side
    // unconfirmed bid holds settlement until 30 min).
    {
        LostExitAndSameSideAsk both;
        both.context.venue.balances = {{"ZEC", D("1"), D("1"), D("0")},
                                       {"USDT", D("1000"), D("1000"), D("0")}};
        both.context.now += minutes(12);
        both.Quote("99.50", "99.52");
        EXPECT_EQ(both.Held(), D("1"));
        EXPECT_EQ(MarketOrders(both).size(), 1u);
        both.strategy.OnFill(both.context,
                             FillOf(Side::kSell, "0.5", "order-2"));
        both.strategy.OnFill(both.context,
                             FillOf(Side::kSell, "0.5", "order-3"));
        EXPECT_EQ(both.Held(), D("1"));

        LostExitAndSameSideAsk neither;
        neither.context.venue.balances = {
            {"ZEC", D("2"), D("2"), D("0")},
            {"USDT", D("1000"), D("1000"), D("0")}};
        neither.context.now += minutes(12);
        neither.Quote("99.50", "99.52");
        EXPECT_EQ(neither.Held(), D("2"));
        ASSERT_EQ(MarketOrders(neither).size(), 2u);
        EXPECT_EQ(MarketOrders(neither)[1].quantity, D("1"));

        auto p = Params();
        p.protection.stop_loss = true;
        Maker over("1", p);
        over.strategy.OnFill(over.context, FillOf(Side::kBuy, "1", "setup"));
        over.context.venue.ack_state = OrderState::kFilled;
        over.Quote("99.99", "100.01");  // order-1 bid 0.5, order-2 ask 0.5
        over.context.venue.ack_state = OrderState::kNew;
        over.context.now += seconds(5);
        over.Quote("99.50", "99.52");  // order-3 market sell 0.5
        over.context.venue.balances = {
            {"ZEC", D("1.2"), D("1.2"), D("0")},
            {"USDT", D("1000"), D("1000"), D("0")}};
        over.context.now += minutes(31);
        over.Quote("99.50", "99.52");  // books 0.5 on order-3 + 0.3 on order-2
        EXPECT_EQ(over.strategy.HeldPositions()->at(kSymbol), D("1.2"));
        ASSERT_EQ(MarketOrders(over).size(), 2u);
        EXPECT_EQ(MarketOrders(over)[1].quantity, D("0.2"));
        over.strategy.OnFill(over.context,
                             FillOf(Side::kSell, "0.5", "order-2"));
        over.strategy.OnFill(over.context,
                             FillOf(Side::kSell, "0.3", "order-3"));
        EXPECT_EQ(over.strategy.HeldPositions()->at(kSymbol), D("1.2"));
    }

    // 3. Buy-side lost exit + lost same-side bid quote with a base-asset fee
    // (0.5 bought less 0.0005 ZEC fee -> 1.4995 held): settles to 1.4995,
    // re-exits the remaining -0.5 short, and skips late partial OnFills.
    for (const char* late_id : {"order-1", "order-3"}) {
        auto p = Params();
        p.protection.stop_loss = true;
        Maker m("2", p);
        m.strategy.OnFill(m.context, FillOf(Side::kSell, "1", "setup-sell"));
        m.Quote("99.99", "100.01");  // order-1 bid 0.5, order-2 ask 0.5
        types::OrderStatus bid_filled =
            StatusOf("order-1", OrderState::kFilled);
        bid_filled.side = Side::kBuy;
        bid_filled.filled_quantity = D("0.5");
        bid_filled.average_fill_price = D("99.90");
        m.strategy.OnOrderUpdate(m.context, bid_filled);

        m.context.now += seconds(5);
        m.Quote("100.48", "100.50");  // pulls order-2, market buys 0.5: order-3
        ASSERT_EQ(MarketOrders(m).size(), 1u);
        EXPECT_EQ(MarketOrders(m)[0].side, Side::kBuy);
        EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));

        m.context.venue.balances = {{"ZEC", D("1.4995"), D("1.4995"), D("0")},
                                    {"USDT", D("1000"), D("1000"), D("0")}};
        m.context.now += minutes(31);
        m.Quote("100.48", "100.50");
        EXPECT_EQ(m.strategy.HeldPositions()->at(kSymbol), D("1.4995"));
        ASSERT_EQ(MarketOrders(m).size(), 2u);
        EXPECT_EQ(MarketOrders(m)[1].side, Side::kBuy);
        EXPECT_EQ(MarketOrders(m)[1].quantity, D("0.5"));

        types::Fill part1 = FillOf(Side::kBuy, "0.2", late_id);
        part1.fee = D("0.0002");
        part1.fee_asset = "ZEC";
        types::Fill part2 = FillOf(Side::kBuy, "0.3", late_id);
        part2.fee = D("0.0003");
        part2.fee_asset = "ZEC";
        m.strategy.OnFill(m.context, part1);
        m.strategy.OnFill(m.context, part2);
        EXPECT_EQ(m.strategy.HeldPositions()->at(kSymbol), D("1.4995"));
    }
}

TEST(MarketMakerProtectionTest,
     SynchronousOnFillDuringGetOrderOrGetBalancesDoesNotDangle) {
    // 1. Synchronous OnFill inside GetOrder for an mUnconfirmed quote fill
    // (both when GetOrder returns kFilled past 11m and when it errors).
    for (const bool known_on_venue : {true, false}) {
        Maker m("1");
        m.context.venue.ack_state = OrderState::kFilled;
        m.Quote("99.99", "100.01");  // order-1 bid 0.5, order-2 ask 0.5
        m.context.venue.ack_state = OrderState::kNew;
        if (known_on_venue) {
            types::OrderStatus st = StatusOf("order-1", OrderState::kFilled);
            st.side = Side::kBuy;
            st.filled_quantity = D("0.5");
            st.average_fill_price = D("99.90");
            m.context.venue.order_states["order-1"] = st;
        } else {
            m.context.venue.get_order_error = types::ErrorCategory::kNetwork;
        }
        m.context.venue.on_get_order = [&](const std::string& id) {
            if (id == "order-1") {
                m.context.venue.on_get_order = nullptr;
                m.strategy.OnFill(m.context,
                                  FillOf(Side::kBuy, "0.5", "order-1"));
            }
        };
        m.context.now += minutes(12);
        m.Quote("99.99", "100.01");
        m.strategy.OnFill(m.context, FillOf(Side::kSell, "0.5", "order-2"));
        EXPECT_EQ(m.strategy.HeldPositions()->at(kSymbol), D("1"));
    }

    // 2. Synchronous OnFill inside GetOrder for an active mExit.
    {
        auto p = Params();
        p.protection.stop_loss = true;
        Maker m("1", p);
        m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));
        m.Quote("99.50", "99.52");  // order-1 market sell 0.5 (acked kNew)
        ASSERT_EQ(MarketOrders(m).size(), 1u);
        types::OrderStatus st = StatusOf("order-1", OrderState::kFilled);
        st.side = Side::kSell;
        st.filled_quantity = D("0.5");
        m.context.venue.order_states["order-1"] = st;
        m.context.venue.on_get_order = [&](const std::string& id) {
            if (id == "order-1") {
                m.context.venue.on_get_order = nullptr;
                m.strategy.OnFill(m.context,
                                  FillOf(Side::kSell, "0.5", "order-1"));
            }
        };
        m.context.now += minutes(12);
        m.Quote("99.50", "99.52");
        EXPECT_EQ(m.strategy.HeldPositions()->at(kSymbol), D("1"));
        EXPECT_EQ(MarketOrders(m).size(), 1u);
    }

    // 3. Synchronous OnFill inside GetBalances during ResolveMissingFill and
    // ResolveMissingExit.
    {
        Maker mf("0");
        mf.context.venue.ack_state = OrderState::kFilled;
        mf.Quote("99.99", "100.01");  // order-1 bid 0.5
        mf.context.venue.ack_state = OrderState::kNew;
        mf.context.venue.balances = {{"ZEC", D("0.5"), D("0.5"), D("0")},
                                     {"USDT", D("1000"), D("1000"), D("0")}};
        mf.context.venue.on_get_balances = [&] {
            mf.context.venue.on_get_balances = nullptr;
            mf.strategy.OnFill(mf.context,
                               FillOf(Side::kBuy, "0.5", "order-1"));
        };
        mf.context.now += minutes(12);
        mf.Quote("99.99", "100.01");
        EXPECT_EQ(mf.strategy.HeldPositions()->at(kSymbol), D("0.5"));

        auto p = Params();
        p.protection.stop_loss = true;
        Maker me("1", p);
        me.strategy.OnFill(me.context, FillOf(Side::kBuy, "0.5"));
        me.Quote("99.50", "99.52");  // order-1 market sell 0.5
        me.context.venue.balances = {{"ZEC", D("1"), D("1"), D("0")},
                                     {"USDT", D("1000"), D("1000"), D("0")}};
        me.context.venue.on_get_balances = [&] {
            me.context.venue.on_get_balances = nullptr;
            me.strategy.OnFill(me.context,
                               FillOf(Side::kSell, "0.5", "order-1"));
        };
        me.context.now += minutes(12);
        me.Quote("99.50", "99.52");
        EXPECT_EQ(me.strategy.HeldPositions()->at(kSymbol), D("1"));
        EXPECT_EQ(MarketOrders(me).size(), 1u);
    }
}

TEST(MarketMakerTest,
     IgnoresStaleActiveUpdateForPulledQuoteAndAdoptsUnansweredOrders) {
    auto p = Params();
    p.quiet_pull = std::chrono::milliseconds(1000);
    p.protection.stop_loss = true;
    Maker m("1", p);

    // 1. Resting quotes order-1 (bid @ 99.90) and order-2 (ask @ 100.10) are
    // pulled on quiet_pull; a late active OnOrderUpdate for order-1 must be
    // ignored (neither re-adopted nor cancelled again).
    m.Quote("99.99", "100.01");
    ASSERT_EQ(m.Orders().size(), 2u);
    m.context.now += seconds(1);
    m.strategy.OnTimer(m.context);
    ASSERT_EQ(m.context.venue.cancelled,
              (std::vector<std::string>{"order-1", "order-2"}));

    types::OrderStatus stale = StatusOf("order-1", OrderState::kNew);
    stale.symbol = kSymbol;
    stale.side = Side::kBuy;
    stale.type = types::OrderType::kLimit;
    stale.quantity = D("0.5");
    stale.limit_price = D("99.90");
    m.strategy.OnOrderUpdate(m.context, stale);
    EXPECT_FALSE(m.strategy.BusyWithOrders());
    EXPECT_EQ(m.context.venue.cancelled.size(), 2u);

    // Next quote places fresh quotes (proving mBids[0] was NOT re-occupied by
    // stale order-1), and here PlaceOrder times out -> recorded in mUnanswered!
    m.context.venue.reject_category = types::ErrorCategory::kTimeout;
    m.Quote("99.99", "100.01");
    m.context.venue.reject_category.reset();
    EXPECT_TRUE(m.strategy.BusyWithOrders());

    // Even while mUnanswered holds a pending bid @ 99.90, a late active update
    // for the previously pulled order-1 is still ignored!
    m.strategy.OnOrderUpdate(m.context, stale);
    EXPECT_TRUE(m.strategy.BusyWithOrders());

    // Genuine unanswered bid order-3 @ 99.90 IS adopted, and unanswered ask
    // clears on grace-expiry kExpired!
    types::OrderStatus live_bid = StatusOf("order-3", OrderState::kNew);
    live_bid.symbol = kSymbol;
    live_bid.side = Side::kBuy;
    live_bid.type = types::OrderType::kLimit;
    live_bid.quantity = D("0.5");
    live_bid.limit_price = D("99.90");
    m.strategy.OnOrderUpdate(m.context, live_bid);
    EXPECT_TRUE(m.strategy.BusyWithOrders());  // ask still unanswered

    types::OrderStatus ask_exp = StatusOf("", OrderState::kExpired);
    ask_exp.symbol = kSymbol;
    ask_exp.side = Side::kSell;
    ask_exp.type = types::OrderType::kLimit;
    ask_exp.quantity = D("0.5");
    ask_exp.limit_price = D("100.10");
    m.strategy.OnOrderUpdate(m.context, ask_exp);
    EXPECT_FALSE(m.strategy.BusyWithOrders());

    // Prove order-3 was adopted into mBids[0]: quiet_pull cancels order-3!
    m.context.now += seconds(1);
    m.strategy.OnTimer(m.context);
    ASSERT_EQ(m.context.venue.cancelled.size(), 3u);
    EXPECT_EQ(m.context.venue.cancelled.back(), "order-3");

    // 2. Unanswered market exit (stop_loss): holds off duplicate exits until
    // adopted or grace-expired!
    m.strategy.OnFill(m.context, FillOf(Side::kBuy, "0.5"));  // +0.5 at 100
    m.context.venue.reject_category = types::ErrorCategory::kTimeout;
    m.Quote("99.50", "99.52");  // stop_loss triggers unanswered market sell
    m.context.venue.reject_category.reset();
    EXPECT_TRUE(m.strategy.BusyWithOrders());
    EXPECT_TRUE(MarketOrders(m).empty());

    // Subsequent quote before resolution must NOT fire a duplicate market sell.
    m.context.now += seconds(1);
    m.Quote("99.50", "99.52");
    EXPECT_TRUE(MarketOrders(m).empty());

    // Grace-expiry kExpired clears unanswered exit -> next quote retries exit!
    types::OrderStatus exit_exp = StatusOf("", OrderState::kExpired);
    exit_exp.symbol = kSymbol;
    exit_exp.side = Side::kSell;
    exit_exp.type = types::OrderType::kMarket;
    exit_exp.quantity = D("0.5");
    m.strategy.OnOrderUpdate(m.context, exit_exp);
    EXPECT_FALSE(m.strategy.BusyWithOrders());

    m.context.now += seconds(1);
    m.Quote("99.50", "99.52");
    ASSERT_EQ(MarketOrders(m).size(), 1u);
    EXPECT_EQ(MarketOrders(m)[0].quantity, D("0.5"));
}

TEST(MarketMakerTest,
     ClosedOrderUpdatesAndFillsKeepUnansweredAliveAndQuietPullPullsAdopted) {
    auto p = Params();
    p.max_quote_age = std::chrono::milliseconds(5000);
    p.quiet_pull = std::chrono::milliseconds(1000);
    Maker m("2", p);  // ample inventory + room on both sides

    m.Quote("99.99", "100.01");  // order-1 bid @ 99.90, order-2 ask @ 100.10
    ASSERT_EQ(m.Orders().size(), 2u);

    // At +6 s, Manage() pulls order-1 and order-2 (too old) and sends
    // replacements at the SAME prices, which fail with kTimeout (with minted
    // client_order_id on the bid).
    m.context.now += seconds(6);
    m.context.venue.reject_category = types::ErrorCategory::kTimeout;
    trading::PendingPlacement pending_bid;
    pending_bid.symbol = kSymbol;
    types::OrderRequest bid_req;
    bid_req.symbol = kSymbol;
    bid_req.side = Side::kBuy;
    bid_req.type = types::OrderType::kLimit;
    bid_req.quantity = D("0.5");
    bid_req.limit_price = D("99.90");
    pending_bid.legs.push_back(
        trading::PendingOrderLeg{bid_req, "cid-bid-new", false});
    trading::SetLastPendingPlacement(&m.context.venue, pending_bid);
    m.Quote("99.99", "100.01");
    trading::ClearLastPendingPlacement(&m.context.venue);
    m.context.venue.reject_category.reset();
    ASSERT_EQ(m.context.venue.cancelled,
              (std::vector<std::string>{"order-1", "order-2"}));
    EXPECT_TRUE(m.strategy.BusyWithOrders());

    // 1. Pulled order-1's kCancelled update (same price, empty client_order_id)
    // must NOT erase the unanswered replacement bid!
    types::OrderStatus old_cancel = StatusOf("order-1", OrderState::kCancelled);
    old_cancel.symbol = kSymbol;
    old_cancel.side = Side::kBuy;
    old_cancel.type = types::OrderType::kLimit;
    old_cancel.quantity = D("0.5");
    old_cancel.limit_price = D("99.90");
    m.strategy.OnOrderUpdate(m.context, old_cancel);

    // 2. A late fill on closed order-1 AND a fill with a different
    // client_order_id must NOT consume the unanswered "cid-bid-new" bid!
    auto closed_fill = FillOf(Side::kBuy, "0.5", "order-1");
    closed_fill.price = D("99.90");
    m.strategy.OnFill(m.context, closed_fill);

    auto other_cid_fill = FillOf(Side::kBuy, "0.5", "foreign-99");
    other_cid_fill.price = D("99.90");
    other_cid_fill.client_order_id = "cid-other";
    m.strategy.OnFill(m.context, other_cid_fill);

    // The real unanswered bid ("cid-bid-new", order-3) arrives active and IS
    // adopted!
    types::OrderStatus real_bid = StatusOf("order-3", OrderState::kNew);
    real_bid.client_order_id = "cid-bid-new";
    real_bid.symbol = kSymbol;
    real_bid.side = Side::kBuy;
    real_bid.type = types::OrderType::kLimit;
    real_bid.quantity = D("0.5");
    real_bid.limit_price = D("99.90");
    m.strategy.OnOrderUpdate(m.context, real_bid);

    // 3. quiet_pull fires (+1 s): pulls order-3 and sets mQuietPulled = true
    // while the unanswered ask @ 100.10 is still pending. When order-4 (the
    // unanswered ask) arrives active during silence, MarketMaker adopts AND
    // immediately pulls order-4 instead of leaving it resting!
    m.context.now += seconds(1);
    m.strategy.OnTimer(m.context);
    ASSERT_EQ(m.context.venue.cancelled,
              (std::vector<std::string>{"order-1", "order-2", "order-3"}));

    types::OrderStatus late_ask = StatusOf("order-4", OrderState::kNew);
    late_ask.symbol = kSymbol;
    late_ask.side = Side::kSell;
    late_ask.type = types::OrderType::kLimit;
    late_ask.quantity = D("0.5");
    late_ask.limit_price = D("100.10");
    m.strategy.OnOrderUpdate(m.context, late_ask);
    EXPECT_FALSE(m.strategy.BusyWithOrders());
    EXPECT_EQ(
        m.context.venue.cancelled,
        (std::vector<std::string>{"order-1", "order-2", "order-3", "order-4"}));
}

}  // namespace
