#include "kestrel/data/schwab_screener.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../app/commands/screen.hpp"
#include "test_helpers.hpp"

namespace kestrel::data {
namespace {

using namespace std::chrono_literals;
using kestrel::testing::D;
using types::ErrorCategory;

// Answers every request with `reply` and keeps the requests.
class FakeHttp : public net::HttpClient {
   public:
    std::function<types::Result<net::HttpResponse>(const net::HttpRequest&)>
        reply = [](const net::HttpRequest&) {
            return types::Result<net::HttpResponse>(
                net::HttpResponse{200, "{}", {}});
        };
    std::vector<net::HttpRequest> requests;

    types::Result<net::HttpResponse> Send(const net::HttpRequest& r) override {
        std::lock_guard lock(mMutex);
        requests.push_back(r);
        return reply(r);
    }

   private:
    std::mutex mMutex;
};

// ---------------------------------------------------------------- names

TEST(MoversNamesTest, ParsesIndexesWithOrWithoutTheDollarInAnyCase) {
    EXPECT_EQ(*ParseMoversIndex("$SPX"), MoversIndex::kSpx);
    EXPECT_EQ(*ParseMoversIndex("spx"), MoversIndex::kSpx);
    EXPECT_EQ(*ParseMoversIndex("$dji"), MoversIndex::kDji);
    EXPECT_EQ(*ParseMoversIndex("COMPX"), MoversIndex::kCompx);
    EXPECT_EQ(*ParseMoversIndex("Nasdaq"), MoversIndex::kNasdaq);
    EXPECT_EQ(*ParseMoversIndex("nyse"), MoversIndex::kNyse);
    EXPECT_EQ(*ParseMoversIndex("otcbb"), MoversIndex::kOtcbb);
    EXPECT_EQ(*ParseMoversIndex("index_all"), MoversIndex::kIndexAll);
    EXPECT_EQ(*ParseMoversIndex("EQUITY_ALL"), MoversIndex::kEquityAll);
}

TEST(MoversNamesTest, RefusesUnknownIndexes) {
    for (const char* text : {"FTSE", "", "$", "$NYSE$", "EQUITY"}) {
        auto index = ParseMoversIndex(text);
        ASSERT_FALSE(index) << text;
        EXPECT_EQ(index.error().category, ErrorCategory::kInvalidArgument);
        EXPECT_NE(index.error().message.find("unknown movers index"),
                  std::string::npos);
    }
}

TEST(MoversNamesTest, IndexIdsRoundTrip) {
    for (const auto index :
         {MoversIndex::kDji, MoversIndex::kCompx, MoversIndex::kSpx,
          MoversIndex::kNyse, MoversIndex::kNasdaq, MoversIndex::kOtcbb,
          MoversIndex::kIndexAll, MoversIndex::kEquityAll}) {
        EXPECT_EQ(*ParseMoversIndex(ToSchwabId(index)), index);
    }
    EXPECT_EQ(ToSchwabId(MoversIndex::kSpx), "$SPX");
    EXPECT_EQ(ToSchwabId(MoversIndex::kNasdaq), "NASDAQ");
}

TEST(MoversNamesTest, ParsesSortsByShortOrSchwabName) {
    EXPECT_EQ(*ParseMoversSort("up"), MoversSort::kPercentChangeUp);
    EXPECT_EQ(*ParseMoversSort("DOWN"), MoversSort::kPercentChangeDown);
    EXPECT_EQ(*ParseMoversSort("Volume"), MoversSort::kVolume);
    EXPECT_EQ(*ParseMoversSort("trades"), MoversSort::kTrades);
    EXPECT_EQ(*ParseMoversSort("percent_change_up"),
              MoversSort::kPercentChangeUp);
    EXPECT_EQ(ToSchwabId(MoversSort::kPercentChangeDown),
              "PERCENT_CHANGE_DOWN");
    auto bad = ParseMoversSort("sideways");
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().category, ErrorCategory::kInvalidArgument);
}

TEST(MoversNamesTest, FrequenciesAreSchwabsSix) {
    for (const int f : {0, 1, 5, 10, 30, 60}) {
        EXPECT_TRUE(IsMoversFrequency(f)) << f;
    }
    for (const int f : {-1, 2, 15, 61, 100}) {
        EXPECT_FALSE(IsMoversFrequency(f)) << f;
    }
}

// ---------------------------------------------------------------- parsing

TEST(ParseMoversTest, ReadsEachEntryAndSkipsThoseWithoutASymbol) {
    auto movers = SchwabScreener::ParseMovers(R"({"screeners":[
        {"symbol":"NVDA","description":"NVIDIA CORP","lastPrice":189.23,
         "volume":45200000,"trades":310000,"netPercentChange":0.0421},
        {"description":"no symbol","lastPrice":1.5},
        "not an object",
        {"symbol":"BRK/B","last":512.1}
    ]})");
    ASSERT_OK(movers);
    ASSERT_EQ(movers->size(), 2u);
    EXPECT_EQ((*movers)[0].symbol, "NVDA");
    EXPECT_EQ((*movers)[0].description, "NVIDIA CORP");
    EXPECT_EQ((*movers)[0].last, D("189.23"));
    EXPECT_EQ((*movers)[0].volume, 45200000);
    EXPECT_EQ((*movers)[0].trades, 310000);
    EXPECT_EQ((*movers)[1].symbol, "BRK/B");
    EXPECT_EQ((*movers)[1].last, D("512.1"));
    EXPECT_FALSE((*movers)[1].volume);
    EXPECT_FALSE((*movers)[1].trades);
}

TEST(ParseMoversTest, AnEmptyListIsNoMovers) {
    auto movers = SchwabScreener::ParseMovers(R"({"screeners":[]})");
    ASSERT_OK(movers);
    EXPECT_TRUE(movers->empty());
}

TEST(ParseMoversTest, RefusesAnAnswerWithoutTheList) {
    for (const char* body :
         {"[]", "not json", R"({"errors":["bad"]})", R"({"screeners":{}})"}) {
        auto movers = SchwabScreener::ParseMovers(body);
        ASSERT_FALSE(movers) << body;
        EXPECT_EQ(movers.error().category, ErrorCategory::kParse) << body;
    }
}

TEST(ParseMoversTest, LeavesAMalformedNumberEmptyAsOnlyTheSymbolIsUsed) {
    auto movers = SchwabScreener::ParseMovers(
        R"({"screeners":[{"symbol":"X","volume":"lots","trades":true,
                          "lastPrice":"n/a","last":12.5}]})");
    ASSERT_OK(movers);
    ASSERT_EQ(movers->size(), 1u);
    EXPECT_EQ((*movers)[0].symbol, "X");
    EXPECT_FALSE((*movers)[0].volume);
    EXPECT_FALSE((*movers)[0].trades);
    EXPECT_EQ((*movers)[0].last, D("12.5"));  // "last" when lastPrice is odd
}

constexpr const char* kQuotes = R"({
  "AAPL":{"assetMainType":"EQUITY","assetSubType":"COE","symbol":"AAPL",
    "quote":{"lastPrice":201.5,"bidPrice":201.49,"askPrice":201.51,
             "closePrice":195.0,"openPrice":196.1,"highPrice":202.0,
             "lowPrice":195.5,"52WeekHigh":260.1,"52WeekLow":164.08,
             "totalVolume":61000000},
    "fundamental":{"avg10DaysVolume":50000000.0},
    "reference":{"description":"Apple Inc"}},
  "SPY":{"assetMainType":"EQUITY","assetSubType":"ETF",
    "quote":{"lastPrice":600},
    "fundamental":{},
    "reference":{"description":"SPDR S&P 500"}},
  "errors":{"invalidSymbols":["NOPE"]}
})";

TEST(ParseQuotesTest, ReadsTheFieldsTheScreenUses) {
    auto quotes = SchwabScreener::ParseQuotes(kQuotes);
    ASSERT_OK(quotes);
    ASSERT_EQ(quotes->size(), 2u);
    const auto& a = (*quotes)[0];
    EXPECT_EQ(a.symbol, "AAPL");
    EXPECT_EQ(a.asset_type, "EQUITY");
    EXPECT_EQ(a.asset_sub_type, "COE");
    EXPECT_EQ(a.description, "Apple Inc");
    EXPECT_EQ(a.last, D("201.5"));
    EXPECT_EQ(a.bid, D("201.49"));
    EXPECT_EQ(a.ask, D("201.51"));
    EXPECT_EQ(a.previous_close, D("195"));
    EXPECT_EQ(a.open, D("196.1"));
    EXPECT_EQ(a.high, D("202"));
    EXPECT_EQ(a.low, D("195.5"));
    EXPECT_EQ(a.high_52w, D("260.1"));
    EXPECT_EQ(a.low_52w, D("164.08"));
    ASSERT_TRUE(a.volume);
    EXPECT_DOUBLE_EQ(*a.volume, 61000000.0);
    ASSERT_TRUE(a.avg_volume_10d);
    EXPECT_DOUBLE_EQ(*a.avg_volume_10d, 50000000.0);
}

TEST(ParseQuotesTest, MissingFieldsAreEmptyAndTheKeyNamesASymbolWithoutOne) {
    auto quotes = SchwabScreener::ParseQuotes(kQuotes);
    ASSERT_OK(quotes);
    const auto& s = (*quotes)[1];
    EXPECT_EQ(s.symbol, "SPY");  // from the key
    EXPECT_EQ(s.asset_sub_type, "ETF");
    EXPECT_EQ(s.last, D("600"));
    EXPECT_FALSE(s.bid);
    EXPECT_FALSE(s.previous_close);
    EXPECT_FALSE(s.volume);
    EXPECT_FALSE(s.avg_volume_10d);
}

TEST(ParseQuotesTest, ReadsTheQuoteTimeAndLeavesAnOddOneEmpty) {
    auto quotes = SchwabScreener::ParseQuotes(
        R"({"A":{"quote":{"quoteTime":1765900800000}},)"
        R"( "B":{"quote":{"quoteTime":"soon"}},)"
        R"( "C":{"quote":{"quoteTime":0}}})");
    ASSERT_OK(quotes);
    ASSERT_EQ(quotes->size(), 3u);
    ASSERT_TRUE((*quotes)[0].quote_time);
    EXPECT_EQ(*(*quotes)[0].quote_time,
              types::FromEpochMillis(1'765'900'800'000));
    EXPECT_FALSE((*quotes)[1].quote_time);
    EXPECT_FALSE((*quotes)[2].quote_time);  // Schwab's 0: none
}

TEST(ParseQuotesTest, SchwabsZeroPricesAreLeftEmpty) {
    auto quotes = SchwabScreener::ParseQuotes(
        R"({"H":{"quote":{"lastPrice":0,"bidPrice":10.5,"askPrice":0,)"
        R"("closePrice":11,"openPrice":0,"highPrice":0,"lowPrice":0,)"
        R"("52WeekHigh":0,"52WeekLow":0,"totalVolume":0}}})");
    ASSERT_OK(quotes);
    ASSERT_EQ(quotes->size(), 1u);
    const auto& h = (*quotes)[0];
    EXPECT_FALSE(h.last);
    EXPECT_EQ(h.bid, D("10.5"));
    EXPECT_FALSE(h.ask);
    EXPECT_EQ(h.previous_close, D("11"));
    EXPECT_FALSE(h.open);
    EXPECT_FALSE(h.high);
    EXPECT_FALSE(h.low);
    EXPECT_FALSE(h.high_52w);
    EXPECT_FALSE(h.low_52w);
    ASSERT_TRUE(h.volume);  // a volume of 0 is a real volume
    EXPECT_DOUBLE_EQ(*h.volume, 0.0);
    // So the saved row and the CSV hold nothing for them, not 0.
    const auto row = app::detail::RecordRow(MeasureQuote(h, 1.0));
    EXPECT_FALSE(row.last);
    EXPECT_FALSE(row.ask);
    EXPECT_FALSE(row.open);
    EXPECT_EQ(app::detail::CsvPrice(h.open), "");
}

TEST(ParseQuotesTest, AnEntryWithoutSectionsHasNoFields) {
    auto quotes =
        SchwabScreener::ParseQuotes(R"({"X":{"assetMainType":"EQUITY"}})");
    ASSERT_OK(quotes);
    ASSERT_EQ(quotes->size(), 1u);
    EXPECT_EQ((*quotes)[0].symbol, "X");
    EXPECT_FALSE((*quotes)[0].last);
    EXPECT_TRUE((*quotes)[0].description.empty());
}

TEST(ParseQuotesTest, RefusesANonObjectOrAMalformedNumber) {
    auto a = SchwabScreener::ParseQuotes("[1,2]");
    ASSERT_FALSE(a);
    EXPECT_EQ(a.error().category, ErrorCategory::kParse);
    auto b =
        SchwabScreener::ParseQuotes(R"({"X":{"quote":{"lastPrice":"n/a"}}})");
    ASSERT_FALSE(b);
    EXPECT_EQ(b.error().category, ErrorCategory::kParse);
    EXPECT_NE(b.error().message.find("lastPrice"), std::string::npos);
    auto c = SchwabScreener::ParseQuotes(
        R"({"X":{"fundamental":{"avg10DaysVolume":true}}})");
    ASSERT_FALSE(c);
    EXPECT_NE(c.error().message.find("avg10DaysVolume"), std::string::npos);
}

TEST(ParseQuotesTest, AMalformedFieldTheFiltersDoNotReadIsLeftEmpty) {
    auto quotes = SchwabScreener::ParseQuotes(
        R"({"X":{"quote":{"lastPrice":10,"52WeekHigh":"n/a","openPrice":[],
                          "highPrice":"x","lowPrice":{},"52WeekLow":false}}})");
    ASSERT_OK(quotes);
    const auto& q = (*quotes)[0];
    EXPECT_EQ(q.last, D("10"));
    EXPECT_FALSE(q.high_52w);
    EXPECT_FALSE(q.low_52w);
    EXPECT_FALSE(q.open);
    EXPECT_FALSE(q.high);
    EXPECT_FALSE(q.low);
}

TEST(ParseQuotesTest, AMalformedFieldTheFiltersReadFailsTheAnswer) {
    for (const char* body : {R"({"X":{"quote":{"bidPrice":"x"}}})",
                             R"({"X":{"quote":{"askPrice":"x"}}})",
                             R"({"X":{"quote":{"closePrice":"x"}}})",
                             R"({"X":{"quote":{"totalVolume":"x"}}})"}) {
        auto quotes = SchwabScreener::ParseQuotes(body);
        ASSERT_FALSE(quotes) << body;
        EXPECT_EQ(quotes.error().category, ErrorCategory::kParse) << body;
    }
}

TEST(ParseQuotesTest, NullFieldsAreEmpty) {
    auto quotes = SchwabScreener::ParseQuotes(
        R"({"X":{"quote":{"lastPrice":null,"totalVolume":null}}})");
    ASSERT_OK(quotes);
    EXPECT_FALSE((*quotes)[0].last);
    EXPECT_FALSE((*quotes)[0].volume);
}

// ---------------------------------------------------------------- screen

// A liquid stock that passes the default filters: $100, up 2%, 2M shares
// a day on average, 3M today, a 1-cent spread.
ScreenQuote Liquid(std::string symbol, const char* last = "102",
                   const char* close = "100") {
    ScreenQuote q;
    q.symbol = std::move(symbol);
    q.asset_type = "EQUITY";
    q.last = D(last);
    q.previous_close = D(close);
    q.bid = D(last) - D("0.005");
    q.ask = D(last) + D("0.005");
    q.volume = 3'000'000;
    q.avg_volume_10d = 2'000'000;
    return q;
}

std::string Reason(const ScreenResult& r, const std::string& symbol) {
    for (const auto& [s, reason] : r.dropped) {
        if (s == symbol) {
            return reason;
        }
    }
    return {};
}

TEST(ApplyScreenTest, KeepsALiquidStockAndWorksOutItsFigures) {
    auto r = ApplyScreen({Liquid("A")}, ScreenFilters{});
    ASSERT_EQ(r.kept.size(), 1u);
    EXPECT_TRUE(r.dropped.empty());
    const auto& row = r.kept[0];
    ASSERT_TRUE(row.change_pct);
    EXPECT_NEAR(*row.change_pct, 2.0, 1e-9);
    ASSERT_TRUE(row.spread_bps);
    EXPECT_NEAR(*row.spread_bps, 0.01 / 102 * 1e4, 1e-9);
    ASSERT_TRUE(row.relative_volume);
    EXPECT_NEAR(*row.relative_volume, 1.5, 1e-12);
}

TEST(ApplyScreenTest, SortsByTheSizeOfTheMoveEitherWayThenSymbol) {
    auto r = ApplyScreen(
        {Liquid("SMALL", "101"), Liquid("DOWN", "95"), Liquid("UP", "103"),
         Liquid("TIE_B", "103"), Liquid("TIE_A", "97")},
        ScreenFilters{});
    ASSERT_EQ(r.kept.size(), 5u);
    EXPECT_EQ(r.kept[0].quote.symbol, "DOWN");
    EXPECT_EQ(r.kept[1].quote.symbol, "TIE_A");
    EXPECT_EQ(r.kept[2].quote.symbol, "TIE_B");
    EXPECT_EQ(r.kept[3].quote.symbol, "UP");
    EXPECT_EQ(r.kept[4].quote.symbol, "SMALL");
}

TEST(ApplyScreenTest, AStockWithoutAPreviousCloseSortsLast) {
    auto none = Liquid("NONE");
    none.previous_close.reset();
    auto r = ApplyScreen({none, Liquid("A", "100.5")}, ScreenFilters{});
    ASSERT_EQ(r.kept.size(), 2u);
    EXPECT_EQ(r.kept[0].quote.symbol, "A");
    EXPECT_FALSE(r.kept[1].change_pct);
}

TEST(ApplyScreenTest, DropsWhatIsNotAStockOrEtfUnlessAskedNotTo) {
    auto option = Liquid("OPT");
    option.asset_type = "OPTION";
    auto untyped = Liquid("UNTYPED");
    untyped.asset_type.clear();
    auto r = ApplyScreen({option, untyped}, ScreenFilters{});
    EXPECT_TRUE(r.kept.empty());
    EXPECT_EQ(Reason(r, "OPT"), "not a stock or ETF (OPTION)");
    EXPECT_EQ(Reason(r, "UNTYPED"), "not a stock or ETF (no type)");
    ScreenFilters all;
    all.equities_only = false;
    EXPECT_EQ(ApplyScreen({option, untyped}, all).kept.size(), 2u);
}

TEST(ApplyScreenTest, DropsACheapStockOrOneWithoutAPrice) {
    auto cheap = Liquid("CHEAP", "4.99", "4.5");
    auto none = Liquid("NONE");
    none.last.reset();
    auto r = ApplyScreen({cheap, none}, ScreenFilters{});
    EXPECT_TRUE(r.kept.empty());
    EXPECT_EQ(Reason(r, "CHEAP"), "price under 5 (4.99)");
    EXPECT_EQ(Reason(r, "NONE"), "no price");
    ScreenFilters any;
    any.min_price = types::Decimal();
    any.max_spread_bps = 0;  // a cent is over 20 bps of $4.99
    EXPECT_EQ(ApplyScreen({cheap}, any).kept.size(), 1u);
}

TEST(ApplyScreenTest, DropsAThinlyTradedStock) {
    auto thin = Liquid("THIN");
    thin.avg_volume_10d = 999'999;
    auto none = Liquid("NONE");
    none.avg_volume_10d.reset();
    auto r = ApplyScreen({thin, none}, ScreenFilters{});
    EXPECT_EQ(Reason(r, "THIN"), "10-day average volume too low (999999)");
    EXPECT_EQ(Reason(r, "NONE"), "no 10-day average volume");
    ScreenFilters any;
    any.min_avg_volume = 0;
    EXPECT_EQ(ApplyScreen({thin, none}, any).kept.size(), 2u);
}

TEST(ApplyScreenTest, DropsAWideOrMissingSpread) {
    auto wide = Liquid("WIDE");
    wide.bid = D("101.8");
    wide.ask = D("102.2");  // about 39 bps
    auto none = Liquid("NONE");
    none.ask.reset();
    auto crossed = Liquid("CROSSED");
    crossed.bid = D("102.1");
    crossed.ask = D("102");
    auto r = ApplyScreen({wide, none, crossed}, ScreenFilters{});
    EXPECT_TRUE(r.kept.empty());
    EXPECT_EQ(Reason(r, "WIDE"), "spread too wide");
    EXPECT_EQ(Reason(r, "NONE"), "no bid and ask");
    EXPECT_EQ(Reason(r, "CROSSED"), "crossed quote");
    // Schwab's 0 for a missing side is no side, not a crossed quote.
    auto no_ask = Liquid("NO_ASK");
    no_ask.ask = types::Decimal();
    auto no_bid = Liquid("NO_BID");
    no_bid.bid = types::Decimal();
    auto one_sided = ApplyScreen({no_ask, no_bid}, ScreenFilters{});
    EXPECT_EQ(Reason(one_sided, "NO_ASK"), "no bid and ask");
    EXPECT_EQ(Reason(one_sided, "NO_BID"), "no bid and ask");
    ScreenFilters any;
    any.max_spread_bps = 0;
    auto kept = ApplyScreen({wide, none}, any);
    ASSERT_EQ(kept.kept.size(), 2u);
}

TEST(ApplyScreenTest, RelativeVolumeAndMoveLimitsApplyOnlyWhenSet) {
    auto quiet = Liquid("QUIET", "100.5");  // 1.5x volume, +0.5%
    ScreenFilters f;
    f.min_relative_volume = 2;
    auto r = ApplyScreen({quiet}, f);
    EXPECT_EQ(Reason(r, "QUIET"), "relative volume too low");
    f.min_relative_volume = 1.5;
    f.min_abs_change_pct = 1;
    r = ApplyScreen({quiet}, f);
    EXPECT_EQ(Reason(r, "QUIET"), "move too small");
    f.min_abs_change_pct = 0.4;
    EXPECT_EQ(ApplyScreen({quiet}, f).kept.size(), 1u);
}

TEST(ApplyScreenTest, LimitsWithoutTheirInputFail) {
    auto novol = Liquid("NOVOL");
    novol.volume.reset();
    auto noclose = Liquid("NOCLOSE");
    noclose.previous_close.reset();
    ScreenFilters f;
    f.min_relative_volume = 0.1;
    f.min_abs_change_pct = 0.1;
    auto r = ApplyScreen({novol, noclose}, f);
    EXPECT_EQ(Reason(r, "NOVOL"), "no relative volume");
    EXPECT_EQ(Reason(r, "NOCLOSE"), "no previous close");
}

TEST(ApplyScreenTest, ReportsTheFirstFilterFailedInInputOrder) {
    auto both = Liquid("BOTH", "4");
    both.avg_volume_10d = 10;
    auto r = ApplyScreen({both, Liquid("OK"), Liquid("CHEAP", "1")},
                         ScreenFilters{});
    ASSERT_EQ(r.dropped.size(), 2u);
    EXPECT_EQ(r.dropped[0].first, "BOTH");
    EXPECT_EQ(r.dropped[0].second, "price under 5 (4)");
    EXPECT_EQ(r.dropped[1].first, "CHEAP");
}

TEST(ScreenNamesTest, ParsesDirectionsAndOrdersInAnyCase) {
    EXPECT_EQ(*ParseScreenDirection("UP"), ScreenDirection::kUp);
    EXPECT_EQ(*ParseScreenDirection("down"), ScreenDirection::kDown);
    EXPECT_EQ(*ParseScreenDirection("Either"), ScreenDirection::kEither);
    EXPECT_FALSE(ParseScreenDirection("sideways"));
    for (const auto order :
         {ScreenOrder::kChange, ScreenOrder::kRelativeVolume,
          ScreenOrder::kPace, ScreenOrder::kVolume, ScreenOrder::kDollarVolume,
          ScreenOrder::kGap, ScreenOrder::kSpread}) {
        EXPECT_EQ(*ParseScreenOrder(ToString(order)), order);
    }
    EXPECT_EQ(*ParseScreenOrder("REL-VOLUME"), ScreenOrder::kRelativeVolume);
    auto bad = ParseScreenOrder("price");
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().category, ErrorCategory::kInvalidArgument);
}

// New York time on a December day (EST, UTC-5).
types::Timestamp NewYork(int day, int hour, int minute, int month = 12) {
    using namespace std::chrono;
    const auto date = sys_days{year{2026} / month / day};
    return types::Timestamp(date + hours(hour + 5) + minutes(minute));
}

TEST(SessionElapsedTest, RunsFromTheOpenToTheCloseOfTheRegularSession) {
    const types::UsEquityCalendar calendar;
    // Wednesday Dec 16 2026.
    EXPECT_FALSE(SessionElapsed(calendar, NewYork(16, 9, 0)));  // pre-market
    EXPECT_DOUBLE_EQ(*SessionElapsed(calendar, NewYork(16, 9, 30)), 0.0);
    EXPECT_DOUBLE_EQ(*SessionElapsed(calendar, NewYork(16, 12, 45)), 0.5);
    EXPECT_DOUBLE_EQ(*SessionElapsed(calendar, NewYork(16, 16, 0)), 1.0);
    EXPECT_DOUBLE_EQ(*SessionElapsed(calendar, NewYork(16, 19, 0)), 1.0);
    // Saturday, and Christmas: a whole session's volume.
    EXPECT_DOUBLE_EQ(*SessionElapsed(calendar, NewYork(19, 11, 0)), 1.0);
    EXPECT_DOUBLE_EQ(*SessionElapsed(calendar, NewYork(25, 11, 0)), 1.0);
    // The day after Thanksgiving closes at 13:00: half of 3.5 hours.
    EXPECT_DOUBLE_EQ(*SessionElapsed(calendar, NewYork(27, 11, 15, 11)), 0.5);
    EXPECT_DOUBLE_EQ(*SessionElapsed(calendar, NewYork(27, 14, 0, 11)), 1.0);
}

TEST(SessionElapsedTest, FollowsNewYorkSummerTime) {
    using namespace std::chrono;
    const types::UsEquityCalendar calendar;
    // Wednesday July 15 2026, EDT (UTC-4): the open is 13:30 UTC.
    const auto day = sys_days{year{2026} / July / 15};
    EXPECT_FALSE(SessionElapsed(calendar, types::Timestamp(day + 13h + 29min)));
    EXPECT_DOUBLE_EQ(
        *SessionElapsed(calendar, types::Timestamp(day + 13h + 30min)), 0.0);
    EXPECT_DOUBLE_EQ(
        *SessionElapsed(calendar, types::Timestamp(day + 16h + 45min)), 0.5);
    // Monday March 9 2026, the day after clocks go forward.
    const auto spring = sys_days{year{2026} / March / 9};
    EXPECT_DOUBLE_EQ(
        *SessionElapsed(calendar, types::Timestamp(spring + 13h + 30min)), 0.0);
}

TEST(MeasureQuoteTest, WorksOutTheGapTheHighDollarVolumeAndPace) {
    auto q = Liquid("A", "90", "100");
    q.open = D("104");
    q.high_52w = D("120");
    const auto row = MeasureQuote(q, 0.25);
    EXPECT_NEAR(*row.change_pct, -10.0, 1e-9);
    EXPECT_NEAR(*row.gap_pct, 4.0, 1e-9);
    EXPECT_NEAR(*row.below_high_pct, 25.0, 1e-9);
    EXPECT_NEAR(*row.relative_volume, 1.5, 1e-12);
    EXPECT_NEAR(*row.pace, 6.0, 1e-12);  // 1.5 in a quarter of the day
    EXPECT_NEAR(*row.dollar_volume, 2'000'000 * 90.0, 1e-3);

    q.last = D("130");  // above Schwab's 52-week high: negative
    EXPECT_NEAR(*MeasureQuote(q, 1.0).below_high_pct, -100.0 / 12.0, 1e-9);
}

TEST(MeasureQuoteTest, ZeroPricesAndNoSessionLeaveFiguresEmpty) {
    auto q = Liquid("A");
    q.open = types::Decimal();      // Schwab's 0 before the open
    q.high_52w = types::Decimal();  // and for a figure it lacks
    const auto row = MeasureQuote(q, std::nullopt);
    EXPECT_FALSE(row.gap_pct);
    EXPECT_FALSE(row.below_high_pct);
    EXPECT_FALSE(row.pace);
    EXPECT_TRUE(row.relative_volume);
    EXPECT_FALSE(MeasureQuote(q, 0.0).pace);  // at the open bell
    q.previous_close = types::Decimal();
    EXPECT_FALSE(MeasureQuote(q, 1.0).change_pct);
}

TEST(ApplyScreenTest, AMissingChangeIsPutDownToTheInputThatIsMissing) {
    ScreenFilters f;
    f.min_price = types::Decimal();
    f.max_spread_bps = 0;
    f.min_abs_change_pct = 1;
    auto halted = Liquid("HALTED");
    halted.last = types::Decimal();  // Schwab's 0
    auto no_close = Liquid("NOCLOSE");
    no_close.previous_close.reset();
    auto r = ApplyScreen({halted, no_close}, f);
    EXPECT_EQ(Reason(r, "HALTED"), "no price");
    EXPECT_EQ(Reason(r, "NOCLOSE"), "no previous close");
    f.min_abs_change_pct = 0;
    f.direction = ScreenDirection::kUp;
    r = ApplyScreen({halted, no_close}, f);
    EXPECT_EQ(Reason(r, "HALTED"), "no price");
    EXPECT_EQ(Reason(r, "NOCLOSE"), "no previous close");

    // The gap needs an open and a previous close; the 52-week limit a last
    // and the high.
    f.direction = ScreenDirection::kEither;
    f.min_abs_gap_pct = 1;
    auto opened = no_close;
    opened.open = D("101");
    r = ApplyScreen({opened, Liquid("NOOPEN")}, f);
    EXPECT_EQ(Reason(r, "NOCLOSE"), "no previous close");
    EXPECT_EQ(Reason(r, "NOOPEN"), "no open");
    f.min_abs_gap_pct = 0;
    f.max_below_high_pct = 5;
    halted.high_52w = D("120");
    auto no_high = Liquid("NOHIGH");
    r = ApplyScreen({halted, no_high}, f);
    EXPECT_EQ(Reason(r, "HALTED"), "no price");
    EXPECT_EQ(Reason(r, "NOHIGH"), "no 52-week high");
}

TEST(ApplyScreenTest, AZeroLastFailsThePriceFilterAsNoPrice) {
    auto halted = Liquid("HALTED");
    halted.last = types::Decimal();  // a quote not from ParseQuotes
    EXPECT_EQ(Reason(ApplyScreen({halted}, ScreenFilters{}), "HALTED"),
              "no price");
}

TEST(ApplyScreenTest, DollarVolumeAndPaceLimits) {
    ScreenFilters f;
    f.min_dollar_volume = 300'000'000;  // 2M a day at 102 is 204M
    auto r = ApplyScreen({Liquid("A")}, f, 0.5);
    EXPECT_EQ(Reason(r, "A"), "average dollar volume too low");

    f = ScreenFilters{};
    f.min_pace = 3.5;  // 1.5x by mid-session is a 3.0x pace
    r = ApplyScreen({Liquid("A")}, f, 0.5);
    EXPECT_EQ(Reason(r, "A"), "pace too low");
    f.min_pace = 2.9;
    EXPECT_EQ(ApplyScreen({Liquid("A")}, f, 0.5).kept.size(), 1u);
    EXPECT_EQ(Reason(ApplyScreen({Liquid("A")}, f, std::nullopt), "A"),
              "no pace before the open");
    auto no_average = Liquid("B");
    no_average.avg_volume_10d.reset();
    f.min_avg_volume = 0;
    EXPECT_EQ(Reason(ApplyScreen({no_average}, f, 0.5), "B"), "no pace");
}

TEST(ApplyScreenTest, DirectionGapAndFiftyTwoWeekHighLimits) {
    ScreenFilters f;
    f.direction = ScreenDirection::kUp;
    auto r = ApplyScreen(
        {Liquid("UP", "102"), Liquid("DOWN", "98"), Liquid("FLAT", "100")}, f);
    ASSERT_EQ(r.kept.size(), 1u);
    EXPECT_EQ(r.kept[0].quote.symbol, "UP");
    EXPECT_EQ(Reason(r, "DOWN"), "not up");
    EXPECT_EQ(Reason(r, "FLAT"), "not up");
    f.direction = ScreenDirection::kDown;
    r = ApplyScreen({Liquid("UP", "102"), Liquid("DOWN", "98")}, f);
    EXPECT_EQ(Reason(r, "UP"), "not down");
    EXPECT_EQ(r.kept.size(), 1u);

    f = ScreenFilters{};
    f.min_abs_gap_pct = 3;
    auto gapped = Liquid("GAP");
    gapped.open = D("96.5");  // -3.5%
    auto small = Liquid("SMALL");
    small.open = D("101");
    r = ApplyScreen({gapped, small, Liquid("NOOPEN")}, f);
    ASSERT_EQ(r.kept.size(), 1u);
    EXPECT_EQ(r.kept[0].quote.symbol, "GAP");
    EXPECT_EQ(Reason(r, "SMALL"), "gap too small");
    EXPECT_EQ(Reason(r, "NOOPEN"), "no open");

    f = ScreenFilters{};
    f.max_below_high_pct = 5;
    auto near = Liquid("NEAR");  // 102 against 105
    near.high_52w = D("105");
    auto far = Liquid("FAR");
    far.high_52w = D("150");
    r = ApplyScreen({near, far, Liquid("NOHIGH")}, f);
    ASSERT_EQ(r.kept.size(), 1u);
    EXPECT_EQ(r.kept[0].quote.symbol, "NEAR");
    EXPECT_EQ(Reason(r, "FAR"), "too far under the 52-week high");
    EXPECT_EQ(Reason(r, "NOHIGH"), "no 52-week high");
}

TEST(ApplyScreenTest, RanksByTheOrderAskedWithMissingFiguresLast) {
    auto busy = Liquid("BUSY");
    busy.volume = 8'000'000;  // 4x
    auto quiet = Liquid("QUIET");
    quiet.volume = 1'000'000;  // 0.5x
    auto wide = Liquid("WIDE");
    wide.bid = D("101.9");
    wide.ask = D("102.1");
    ScreenFilters f;
    f.max_spread_bps = 0;
    f.order = ScreenOrder::kRelativeVolume;
    auto r = ApplyScreen({quiet, wide, busy}, f);
    ASSERT_EQ(r.kept.size(), 3u);
    EXPECT_EQ(r.kept[0].quote.symbol, "BUSY");
    EXPECT_EQ(r.kept[1].quote.symbol, "WIDE");  // 1.5x
    EXPECT_EQ(r.kept[2].quote.symbol, "QUIET");

    f.order = ScreenOrder::kSpread;  // narrowest first
    auto no_bid = Liquid("NOBID");
    no_bid.bid.reset();
    r = ApplyScreen({wide, no_bid, busy}, f);
    ASSERT_EQ(r.kept.size(), 3u);
    EXPECT_EQ(r.kept[0].quote.symbol, "BUSY");
    EXPECT_EQ(r.kept[1].quote.symbol, "WIDE");
    EXPECT_EQ(r.kept[2].quote.symbol, "NOBID");  // no spread: last

    f.order = ScreenOrder::kGap;
    auto gap_up = Liquid("GAPUP");
    gap_up.open = D("103");
    auto gap_down = Liquid("GAPDOWN");
    gap_down.open = D("95");
    r = ApplyScreen({gap_up, busy, gap_down}, f);
    ASSERT_EQ(r.kept.size(), 3u);
    EXPECT_EQ(r.kept[0].quote.symbol, "GAPDOWN");  // 5% either way
    EXPECT_EQ(r.kept[1].quote.symbol, "GAPUP");
    EXPECT_EQ(r.kept[2].quote.symbol, "BUSY");
}

// ---------------------------------------------------------------- requests

class SchwabScreenerTest : public ::testing::Test {
   protected:
    void SetUp() override {
        mDir = std::filesystem::temp_directory_path() /
               ("kestrel-schwab-screener-" +
                std::string(::testing::UnitTest::GetInstance()
                                ->current_test_info()
                                ->name()));
        std::filesystem::remove_all(mDir);
        std::filesystem::create_directories(mDir);
        const config::SchwabTokenStore store(mDir / "tokens.json");
        const auto now = types::Now();
        ASSERT_OK(store.Save({"access", "refresh", now + 1h, now + 72h}));
        mAuth = std::make_shared<SchwabAuth>(
            config::SchwabCredentials{"key", "secret"}, store,
            std::make_shared<FakeHttp>(), "https://127.0.0.1:8182");
        ASSERT_OK(mAuth->Load());
        mHttp = std::make_shared<FakeHttp>();
    }
    void TearDown() override { std::filesystem::remove_all(mDir); }

    SchwabScreener Screener(std::size_t batch = 100) {
        SchwabScreener::Options options;
        options.base_url = "https://api.test/marketdata/v1";
        options.quote_batch = batch;
        options.sleeper = [this](std::chrono::milliseconds d) {
            mSlept.push_back(d);
        };
        return SchwabScreener(std::make_shared<SchwabApi>(
                                  mAuth, mHttp, SchwabApi::Options{1000, 1000}),
                              std::move(options));
    }

    std::filesystem::path mDir;
    std::shared_ptr<SchwabAuth> mAuth;
    std::shared_ptr<FakeHttp> mHttp;
    std::vector<std::chrono::milliseconds> mSlept;
};

TEST_F(SchwabScreenerTest, AsksForTheIndexsMoversWithTheDollarEncoded) {
    mHttp->reply = [](const net::HttpRequest&) {
        return types::Result<net::HttpResponse>(net::HttpResponse{
            200, R"({"screeners":[{"symbol":"NVDA"},{"symbol":"AMD"}]})", {}});
    };
    auto movers =
        Screener().Movers(MoversIndex::kSpx, MoversSort::kPercentChangeUp, 5);
    ASSERT_OK(movers);
    ASSERT_EQ(movers->size(), 2u);
    EXPECT_EQ((*movers)[1].symbol, "AMD");
    ASSERT_EQ(mHttp->requests.size(), 1u);
    const auto& r = mHttp->requests[0];
    EXPECT_EQ(r.method, net::HttpMethod::kGet);
    EXPECT_EQ(r.url, "https://api.test/marketdata/v1/movers/%24SPX");
    EXPECT_EQ(r.query.at("sort"), "PERCENT_CHANGE_UP");
    EXPECT_EQ(r.query.at("frequency"), "5");
    EXPECT_EQ(r.headers.at("Authorization"), "Bearer access");
}

TEST_F(SchwabScreenerTest, AnIndexWithoutADollarIsSentAsIs) {
    mHttp->reply = [](const net::HttpRequest&) {
        return types::Result<net::HttpResponse>(
            net::HttpResponse{200, R"({"screeners":[]})", {}});
    };
    ASSERT_OK(
        Screener().Movers(MoversIndex::kEquityAll, MoversSort::kVolume, 0));
    EXPECT_EQ(mHttp->requests[0].url,
              "https://api.test/marketdata/v1/movers/EQUITY_ALL");
    EXPECT_EQ(mHttp->requests[0].query.at("sort"), "VOLUME");
}

TEST_F(SchwabScreenerTest, RefusesAFrequencySchwabDoesNotTakeWithoutAsking) {
    auto movers = Screener().Movers(MoversIndex::kSpx, MoversSort::kVolume, 2);
    ASSERT_FALSE(movers);
    EXPECT_EQ(movers.error().category, ErrorCategory::kInvalidArgument);
    EXPECT_TRUE(mHttp->requests.empty());
}

TEST_F(SchwabScreenerTest, AFailedRequestIsReturnedNamingTheIndex) {
    mHttp->reply = [](const net::HttpRequest&) {
        return types::Result<net::HttpResponse>(
            types::MakeError(ErrorCategory::kRejected, "bad request", 400));
    };
    auto movers = Screener().Movers(MoversIndex::kSpx, MoversSort::kVolume, 0);
    ASSERT_FALSE(movers);
    EXPECT_EQ(movers.error().category, ErrorCategory::kRejected);
    EXPECT_NE(movers.error().message.find("schwab movers $SPX"),
              std::string::npos);
    EXPECT_EQ(mHttp->requests.size(), 1u);  // not transient: not retried
}

TEST_F(SchwabScreenerTest, RetriesATransientFailure) {
    int calls = 0;
    mHttp->reply = [&calls](const net::HttpRequest&) {
        if (++calls == 1) {
            return types::Result<net::HttpResponse>(
                types::MakeError(ErrorCategory::kServer, "busy", 503));
        }
        return types::Result<net::HttpResponse>(
            net::HttpResponse{200, R"({"screeners":[{"symbol":"X"}]})", {}});
    };
    auto movers = Screener().Movers(MoversIndex::kNyse, MoversSort::kTrades, 0);
    ASSERT_OK(movers);
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(mSlept.size(), 1u);
}

TEST_F(SchwabScreenerTest, AMalformedAnswerIsAParseErrorNamingTheIndex) {
    mHttp->reply = [](const net::HttpRequest&) {
        return types::Result<net::HttpResponse>(
            net::HttpResponse{200, "{}", {}});
    };
    auto movers =
        Screener().Movers(MoversIndex::kNasdaq, MoversSort::kVolume, 0);
    ASSERT_FALSE(movers);
    EXPECT_EQ(movers.error().category, ErrorCategory::kParse);
    EXPECT_NE(movers.error().message.find("NASDAQ"), std::string::npos);
}

TEST_F(SchwabScreenerTest, QuotesGoInBatchesAndComeBackTogether) {
    mHttp->reply = [](const net::HttpRequest& r) {
        std::string body = "{";
        std::string list = r.query.at("symbols");
        std::size_t start = 0;
        bool first = true;
        while (start <= list.size()) {
            const auto comma = list.find(',', start);
            const auto s = list.substr(start, comma == std::string::npos
                                                  ? std::string::npos
                                                  : comma - start);
            body += (first ? "" : ",") + std::string("\"") + s +
                    R"(":{"assetMainType":"EQUITY","quote":{"lastPrice":10}})";
            first = false;
            if (comma == std::string::npos) {
                break;
            }
            start = comma + 1;
        }
        return types::Result<net::HttpResponse>(
            net::HttpResponse{200, body + "}", {}});
    };
    auto quotes = Screener(2).Quotes({"A", "B", "C"});
    ASSERT_OK(quotes);
    ASSERT_EQ(quotes->size(), 3u);
    ASSERT_EQ(mHttp->requests.size(), 2u);
    EXPECT_EQ(mHttp->requests[0].url, "https://api.test/marketdata/v1/quotes");
    EXPECT_EQ(mHttp->requests[0].query.at("symbols"), "A,B");
    EXPECT_EQ(mHttp->requests[0].query.at("fields"),
              "quote,fundamental,reference");
    EXPECT_EQ(mHttp->requests[1].query.at("symbols"), "C");
}

TEST_F(SchwabScreenerTest, QuotesComeBackInTheOrderAsked) {
    // Schwab's answer is an object, so its keys come back sorted.
    mHttp->reply = [](const net::HttpRequest&) {
        return types::Result<net::HttpResponse>(net::HttpResponse{
            200,
            R"({"A":{"symbol":"A"},"B":{"symbol":"B"},"C":{"symbol":"C"},
                "EXTRA":{"symbol":"EXTRA"}})",
            {}});
    };
    auto quotes = Screener().Quotes({"c", "A", "B"});
    ASSERT_OK(quotes);
    ASSERT_EQ(quotes->size(), 4u);
    EXPECT_EQ((*quotes)[0].symbol, "C");  // asked as "c"
    EXPECT_EQ((*quotes)[1].symbol, "A");
    EXPECT_EQ((*quotes)[2].symbol, "B");
    EXPECT_EQ((*quotes)[3].symbol, "EXTRA");  // not asked for: last
}

TEST_F(SchwabScreenerTest, NoSymbolsAsksNothing) {
    auto quotes = Screener().Quotes({});
    ASSERT_OK(quotes);
    EXPECT_TRUE(quotes->empty());
    EXPECT_TRUE(mHttp->requests.empty());
}

TEST_F(SchwabScreenerTest, AZeroBatchSizeIsTakenAsOne) {
    mHttp->reply = [](const net::HttpRequest&) {
        return types::Result<net::HttpResponse>(
            net::HttpResponse{200, "{}", {}});
    };
    ASSERT_OK(Screener(0).Quotes({"A", "B"}));
    EXPECT_EQ(mHttp->requests.size(), 2u);
}

TEST_F(SchwabScreenerTest, AFailedQuoteBatchFailsTheWhole) {
    int calls = 0;
    mHttp->reply = [&calls](const net::HttpRequest&) {
        if (++calls == 2) {
            return types::Result<net::HttpResponse>(
                types::MakeError(ErrorCategory::kRejected, "no", 400));
        }
        return types::Result<net::HttpResponse>(
            net::HttpResponse{200, "{}", {}});
    };
    auto quotes = Screener(1).Quotes({"A", "B", "C"});
    ASSERT_FALSE(quotes);
    EXPECT_NE(quotes.error().message.find("schwab quotes"), std::string::npos);
    EXPECT_EQ(calls, 2);
}

TEST_F(SchwabScreenerTest, AMalformedQuoteAnswerIsAParseError) {
    mHttp->reply = [](const net::HttpRequest&) {
        return types::Result<net::HttpResponse>(
            net::HttpResponse{200, "[]", {}});
    };
    auto quotes = Screener().Quotes({"A"});
    ASSERT_FALSE(quotes);
    EXPECT_EQ(quotes.error().category, ErrorCategory::kParse);
    EXPECT_NE(quotes.error().message.find("schwab quotes"), std::string::npos);
}

}  // namespace
}  // namespace kestrel::data

// ---------------------------------------------------------------- command

namespace kestrel::app {
namespace {

using data::MoversIndex;
using data::MoversSort;
using kestrel::testing::D;

data::ScreenQuote Quote(std::string symbol, const char* last,
                        const char* close) {
    data::ScreenQuote q;
    q.symbol = std::move(symbol);
    q.asset_type = "EQUITY";
    q.description = q.symbol + " Inc";
    q.last = D(last);
    q.previous_close = D(close);
    q.bid = D(last) - D("0.01");
    q.ask = D(last) + D("0.01");
    q.volume = 4'000'000;
    q.avg_volume_10d = 2'000'000;
    return q;
}

struct FakeSource {
    std::vector<std::tuple<MoversIndex, MoversSort, int>> movers_calls;
    std::vector<std::vector<std::string>> quote_calls;
    std::map<MoversSort, std::vector<std::string>> movers;
    std::vector<data::ScreenQuote> quotes;
    bool fail_movers = false;
    bool fail_quotes = false;
    // Wednesday Dec 16 2026 12:45 New York: half the session gone.
    types::Timestamp now = types::FromEpochSeconds(1'797'443'100);

    ScreenSource Source() {
        ScreenSource s;
        s.now = [this] { return now; };
        s.movers =
            [this](MoversIndex index, MoversSort sort,
                   int frequency) -> types::Result<std::vector<data::Mover>> {
            movers_calls.emplace_back(index, sort, frequency);
            if (fail_movers) {
                return types::MakeError(types::ErrorCategory::kRejected,
                                        "schwab movers $SPX: refused", 400);
            }
            std::vector<data::Mover> out;
            for (const auto& symbol : movers[sort]) {
                out.push_back(data::Mover{symbol, {}, {}, {}, {}});
            }
            return out;
        };
        s.quotes = [this](const std::vector<std::string>& symbols)
            -> types::Result<std::vector<data::ScreenQuote>> {
            quote_calls.push_back(symbols);
            if (fail_quotes) {
                return types::MakeError(types::ErrorCategory::kServer,
                                        "schwab quotes: down", 503);
            }
            std::vector<data::ScreenQuote> out;
            for (const auto& q : quotes) {
                if (std::ranges::find(symbols, q.symbol) != symbols.end()) {
                    out.push_back(q);
                }
            }
            return out;
        };
        return s;
    }
};

TEST(RunScreenTest, AsksEachIndexBySortAndQuotesTheMoversOnce) {
    FakeSource fake;
    fake.movers[MoversSort::kPercentChangeUp] = {"UP", "BOTH"};
    fake.movers[MoversSort::kPercentChangeDown] = {"DOWN", "BOTH"};
    fake.movers[MoversSort::kVolume] = {"CHEAP"};
    fake.quotes = {Quote("UP", "110", "100"), Quote("DOWN", "93", "100"),
                   Quote("BOTH", "101", "100"), Quote("CHEAP", "3", "2.5")};
    ScreenOptions opts;
    opts.indexes = {MoversIndex::kNyse, MoversIndex::kNasdaq};
    opts.frequency = 10;
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, fake.Source(), out), 0);
    ASSERT_EQ(fake.movers_calls.size(), 6u);
    EXPECT_EQ(
        fake.movers_calls[0],
        std::make_tuple(MoversIndex::kNyse, MoversSort::kPercentChangeUp, 10));
    EXPECT_EQ(fake.movers_calls[5],
              std::make_tuple(MoversIndex::kNasdaq, MoversSort::kVolume, 10));
    ASSERT_EQ(fake.quote_calls.size(), 1u);
    EXPECT_EQ(fake.quote_calls[0],
              (std::vector<std::string>{"UP", "BOTH", "DOWN", "CHEAP"}));

    const std::string text = out.str();
    EXPECT_NE(text.find("Screen: movers of NYSE, NASDAQ by PERCENT_CHANGE_UP, "
                        "PERCENT_CHANGE_DOWN, VOLUME (frequency 10): 4 "
                        "symbols, 3 kept"),
              std::string::npos)
        << text;
    const auto up = text.find("\nUP ");
    const auto down = text.find("\nDOWN ");
    const auto both = text.find("\nBOTH ");
    ASSERT_NE(up, std::string::npos) << text;
    ASSERT_NE(down, std::string::npos) << text;
    ASSERT_NE(both, std::string::npos) << text;
    EXPECT_LT(up, down);  // +10% before -7%
    EXPECT_LT(down, both);
    EXPECT_NE(text.find("+10.00%"), std::string::npos) << text;
    EXPECT_NE(text.find("-7.00%"), std::string::npos) << text;
    EXPECT_NE(text.find("4.0M"), std::string::npos) << text;
    EXPECT_NE(text.find("2.00x"), std::string::npos) << text;
    EXPECT_NE(text.find("UP Inc"), std::string::npos) << text;
    EXPECT_NE(
        text.find("1 dropped (1 price under 5; --show-dropped lists them)"),
        std::string::npos)
        << text;
    EXPECT_NE(text.find("REL VOL is today's volume so far"), std::string::npos);
}

TEST(RunScreenTest, AsksEachIndexAndSortOnceHoweverOftenGiven) {
    FakeSource fake;
    fake.movers[MoversSort::kPercentChangeUp] = {"A"};
    fake.movers[MoversSort::kVolume] = {"A"};
    fake.quotes = {Quote("A", "51", "50")};
    ScreenOptions opts;
    opts.indexes = {MoversIndex::kSpx, MoversIndex::kNyse, MoversIndex::kSpx};
    opts.sorts = {MoversSort::kPercentChangeUp, MoversSort::kVolume,
                  MoversSort::kPercentChangeUp};
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, fake.Source(), out), 0);
    ASSERT_EQ(fake.movers_calls.size(), 4u);  // 2 indexes x 2 sorts
    EXPECT_EQ(fake.movers_calls[1],
              std::make_tuple(MoversIndex::kSpx, MoversSort::kVolume, 0));
    EXPECT_EQ(
        fake.movers_calls[2],
        std::make_tuple(MoversIndex::kNyse, MoversSort::kPercentChangeUp, 0));
    EXPECT_NE(out.str().find("movers of $SPX, NYSE by PERCENT_CHANGE_UP, "
                             "VOLUME (frequency 0)"),
              std::string::npos)
        << out.str();
}

TEST(RunScreenTest, AddsTheWatchlistAndCountsUnquotedSymbolsAsDropped) {
    FakeSource fake;
    fake.movers[MoversSort::kVolume] = {"A"};
    fake.quotes = {Quote("A", "51", "50"), Quote("W", "20", "20")};
    ScreenOptions opts;
    opts.sorts = {MoversSort::kVolume};
    opts.symbols = {"W", "A", "GONE"};
    opts.show_dropped = true;
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, fake.Source(), out), 0);
    EXPECT_EQ(fake.quote_calls[0],
              (std::vector<std::string>{"A", "W", "GONE"}));
    const std::string text = out.str();
    EXPECT_NE(text.find("3 symbols given: 3 symbols, 2 kept"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("Dropped:\n  GONE: no quote\n"), std::string::npos)
        << text;
}

TEST(RunScreenTest, AQuoteForASymbolNotAskedForIsLeftOut) {
    FakeSource fake;
    fake.quotes = {Quote("W", "20", "19"), Quote("EXTRA", "30", "20")};
    auto source = fake.Source();
    source.quotes = [&fake](const std::vector<std::string>&)
        -> types::Result<std::vector<data::ScreenQuote>> {
        return fake.quotes;  // answers with a symbol it was not asked for
    };
    ScreenOptions opts;
    opts.no_movers = true;
    opts.symbols = {"W"};
    opts.show_dropped = true;
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, source, out), 0);
    EXPECT_NE(out.str().find(": 1 symbol, 1 kept"), std::string::npos)
        << out.str();
    EXPECT_EQ(out.str().find("EXTRA"), std::string::npos) << out.str();
}

TEST(RunScreenTest, TheWatchlistIsCountedOnceWhateverItsCase) {
    FakeSource fake;
    fake.quotes = {Quote("AAPL", "20", "19")};
    ScreenOptions opts;
    opts.no_movers = true;
    opts.symbols = {"AAPL", "aapl"};
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, fake.Source(), out), 0);
    EXPECT_EQ(fake.quote_calls[0], (std::vector<std::string>{"AAPL"}));
    EXPECT_NE(out.str().find("Screen: 1 symbol given: 1 symbol, 1 kept"),
              std::string::npos)
        << out.str();
}

TEST(RunScreenTest, NoMoversScreensOnlyTheWatchlist) {
    FakeSource fake;
    fake.quotes = {Quote("W", "20", "19")};
    ScreenOptions opts;
    opts.no_movers = true;
    opts.symbols = {"W"};
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, fake.Source(), out), 0);
    EXPECT_TRUE(fake.movers_calls.empty());
    EXPECT_NE(out.str().find("Screen: 1 symbol given: 1 symbol, 1 kept"),
              std::string::npos)
        << out.str();
}

TEST(RunScreenTest, NoMoversAndNoWatchlistAsksForNoQuotes) {
    FakeSource fake;
    ScreenOptions opts;
    opts.sorts = {MoversSort::kVolume};
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, fake.Source(), out), 0);
    EXPECT_TRUE(fake.quote_calls.empty());
    EXPECT_NE(out.str().find(": 0 symbols\n"), std::string::npos) << out.str();
}

TEST(RunScreenTest, NothingKeptPrintsNoTable) {
    FakeSource fake;
    fake.movers[MoversSort::kVolume] = {"CHEAP"};
    fake.quotes = {Quote("CHEAP", "1", "1")};
    ScreenOptions opts;
    opts.sorts = {MoversSort::kVolume};
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, fake.Source(), out), 0);
    EXPECT_EQ(out.str().find("SYMBOL"), std::string::npos) << out.str();
    EXPECT_NE(out.str().find("0 kept"), std::string::npos) << out.str();
}

TEST(RunScreenTest, AFailedMoversRequestFailsWithoutQuoting) {
    FakeSource fake;
    fake.fail_movers = true;
    std::ostringstream out;
    EXPECT_EQ(RunScreen(ScreenOptions{}, fake.Source(), out), 1);
    EXPECT_EQ(fake.movers_calls.size(), 1u);
    EXPECT_TRUE(fake.quote_calls.empty());
    EXPECT_TRUE(out.str().empty());
}

TEST(RunScreenTest, AFailedQuoteRequestFailsWithoutATable) {
    FakeSource fake;
    fake.movers[MoversSort::kVolume] = {"A"};
    fake.fail_quotes = true;
    ScreenOptions opts;
    opts.sorts = {MoversSort::kVolume};
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, fake.Source(), out), 1);
    EXPECT_TRUE(out.str().empty()) << out.str();  // not even the header
}

TEST(RunScreenTest, SymbolsMatchWhateverTheirCase) {
    FakeSource fake;
    fake.movers[MoversSort::kVolume] = {"brk/b", "A"};
    fake.quotes = {Quote("A", "51", "50"), Quote("BRK/B", "500", "490")};
    // Schwab answers in upper case; the fake quotes a symbol asked in any.
    auto source = fake.Source();
    source.quotes = [&fake](const std::vector<std::string>& symbols)
        -> types::Result<std::vector<data::ScreenQuote>> {
        fake.quote_calls.push_back(symbols);
        return fake.quotes;
    };
    ScreenOptions opts;
    opts.sorts = {MoversSort::kVolume};
    opts.symbols = {"BRK/B", "a"};
    opts.show_dropped = true;
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, source, out), 0);
    EXPECT_EQ(fake.quote_calls[0], (std::vector<std::string>{"brk/b", "A"}));
    EXPECT_NE(out.str().find(": 2 symbols, 2 kept"), std::string::npos)
        << out.str();
    EXPECT_EQ(out.str().find("no quote"), std::string::npos) << out.str();
}

TEST(ScreenFormatTest, SharesAreAbbreviated) {
    EXPECT_EQ(detail::Shares(std::nullopt), "-");
    EXPECT_EQ(detail::Shares(999.0), "999");
    EXPECT_EQ(detail::Shares(1234.0), "1.2K");
    EXPECT_EQ(detail::Shares(45'200'000.0), "45.2M");
    EXPECT_EQ(detail::Shares(3'100'000'000.0), "3.1B");
}

TEST(ScreenFormatTest, FiguresHaveTheirSignSuffixAndColumns) {
    EXPECT_EQ(detail::Fixed(std::nullopt, 2, "%"), "-");
    EXPECT_EQ(detail::Fixed(2.0, 2, "%", true), "+2.00%");
    EXPECT_EQ(detail::Fixed(-7.0, 2, "%", true), "-7.00%");
    EXPECT_EQ(detail::Fixed(1.5, 2, "x"), "1.50x");
    const std::string line = detail::ScreenLine(
        {"AVERYLONGSYMBOL", "1", "2", "3", "4", "5", "6", "7", "8"},
        std::string(300, 'd'));  // nothing is cut short
    EXPECT_NE(line.find("AVERYLONGSYMBOL"), std::string::npos);
    EXPECT_NE(line.find(std::string(300, 'd')), std::string::npos);
    EXPECT_EQ(
        detail::ScreenLine({"A", "1", "2", "3", "4", "5", "6", "7", "8"}, "D"),
        "A                 1        2       3        4        5       6       7"
        "        8  D");
}

TEST(ScreenFormatTest,
     ASymbolListSplitsOnCommasSpacesAndLinesAndSkipsComments) {
    EXPECT_EQ(detail::ParseSymbolList("aapl, msft\r\n# a comment, NVDA\n"
                                      "BRK/B\tspy # trailing, comment\n\n,,"),
              (std::vector<std::string>{"AAPL", "MSFT", "BRK/B", "SPY"}));
    EXPECT_TRUE(detail::ParseSymbolList("").empty());
    EXPECT_EQ(detail::ParseSymbolList("\xEF\xBB\xBF"
                                      "aapl\nmsft"),
              (std::vector<std::string>{"AAPL", "MSFT"}));  // a BOM
    EXPECT_TRUE(detail::ParseSymbolList("# only a comment").empty());
}

TEST(ScreenFormatTest, CsvFieldsAreQuotedOnlyWhenTheyNeedIt) {
    EXPECT_EQ(detail::CsvField("APPLE INC"), "APPLE INC");
    EXPECT_EQ(detail::CsvField("ALPHABET, INC"), "\"ALPHABET, INC\"");
    EXPECT_EQ(detail::CsvField("THE \"Q\" FUND"), "\"THE \"\"Q\"\" FUND\"");
    EXPECT_EQ(detail::CsvNumber(std::nullopt, 2), "");
    EXPECT_EQ(detail::CsvNumber(52'800'000.0, 0), "52800000");
}

TEST(ScreenFormatTest, ThePaceNoteSaysWhatThePaceMeansNow) {
    EXPECT_NE(detail::PaceNote(std::nullopt).find("to have opened"),
              std::string::npos);
    EXPECT_NE(detail::PaceNote(0.37).find("(37%)"), std::string::npos);
    EXPECT_NE(detail::PaceNote(1.0).find("equals REL VOL"), std::string::npos);
}

TEST(RunScreenTest, CsvGoesToOutAndTheRestToNotes) {
    FakeSource fake;
    auto a = Quote("A", "51", "50");
    a.description = "A, THE COMPANY";
    a.quote_time = types::FromEpochSeconds(1'797'443'000);
    fake.quotes = {a, Quote("CHEAP", "2", "1")};
    ScreenOptions opts;
    opts.no_movers = true;
    opts.symbols = {"A", "CHEAP"};
    opts.format = ScreenFormat::kCsv;
    std::ostringstream out;
    std::ostringstream notes;
    EXPECT_EQ(RunScreen(opts, fake.Source(), out, notes), 0);
    std::istringstream lines(out.str());
    std::string header;
    std::string row;
    std::string extra;
    ASSERT_TRUE(std::getline(lines, header));
    ASSERT_TRUE(std::getline(lines, row));
    EXPECT_FALSE(std::getline(lines, extra)) << out.str();
    EXPECT_EQ(header, detail::kCsvHeader);
    EXPECT_EQ(row.rfind("1,A,\"A, THE COMPANY\",EQUITY,,51,50.99,51.01,50,,,"
                        "2.0000,,,4000000,2000000,102000000,2.0000,4.0000,",
                        0),
              0u)
        << row;
    EXPECT_NE(row.find(",2026-12-16T17:43:20"), std::string::npos) << row;
    EXPECT_NE(notes.str().find("Screen: 2 symbols given: 2 symbols, 1 kept"),
              std::string::npos)
        << notes.str();
    EXPECT_NE(notes.str().find("1 dropped (1 price under 5"),
              std::string::npos);
    EXPECT_EQ(notes.str().find("REL VOL"), std::string::npos);
}

TEST(RunScreenTest, SymbolsFormatPrintsOneKeptSymbolALineUpToTheLimit) {
    FakeSource fake;
    fake.quotes = {Quote("SMALL", "50.5", "50"), Quote("BIG", "60", "50"),
                   Quote("MID", "52", "50")};
    ScreenOptions opts;
    opts.no_movers = true;
    opts.symbols = {"SMALL", "BIG", "MID"};
    opts.format = ScreenFormat::kSymbols;
    opts.limit = 2;
    std::ostringstream out;
    std::ostringstream notes;
    EXPECT_EQ(RunScreen(opts, fake.Source(), out, notes), 0);
    EXPECT_EQ(out.str(), "BIG\nMID\n");
    EXPECT_NE(notes.str().find("1 more kept, not shown (--limit 2)"),
              std::string::npos)
        << notes.str();
}

TEST(RunScreenTest, TheTableHasGapAndPaceAndSaysWhatPaceMeans) {
    FakeSource fake;
    auto a = Quote("A", "51", "50");
    a.open = D("49");
    fake.quotes = {a};
    ScreenOptions opts;
    opts.no_movers = true;
    opts.symbols = {"A"};
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, fake.Source(), out), 0);
    const std::string text = out.str();
    EXPECT_NE(text.find("GAP"), std::string::npos) << text;
    EXPECT_NE(text.find("PACE"), std::string::npos);
    EXPECT_NE(text.find("-2.00%"), std::string::npos);  // the gap
    EXPECT_NE(text.find("4.00x"), std::string::npos);   // 2x at half time
    EXPECT_NE(text.find("regular session gone (50%)"), std::string::npos);
}

TEST(RunScreenTest, StoresEverySymbolWithHowItWasJudged) {
    FakeSource fake;
    auto big = Quote("BIG", "60", "50");
    big.open = D("55");
    fake.quotes = {Quote("SMALL", "50.5", "50"), big, Quote("CHEAP", "2", "1")};
    std::vector<db::ScreenRecord> saved;
    auto source = fake.Source();
    source.store =
        [&saved](
            const db::ScreenRecord& record) -> types::Result<std::int64_t> {
        saved.push_back(record);
        return 42;
    };
    ScreenOptions opts;
    opts.no_movers = true;
    opts.symbols = {"SMALL", "BIG", "CHEAP", "GONE"};
    opts.limit = 1;  // printed, not saved, at most one
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, source, out), 0);
    EXPECT_NE(out.str().find("Saved as screen 42"), std::string::npos);
    ASSERT_EQ(saved.size(), 1u);
    const auto& record = saved[0];
    EXPECT_EQ(record.taken_at, fake.now);
    EXPECT_EQ(record.venue, "schwab");
    EXPECT_EQ(record.request, "4 symbols given");
    EXPECT_NE(record.filters.find("min_price=5 min_avg_volume=1000000"),
              std::string::npos)
        << record.filters;
    EXPECT_NE(record.filters.find("order=change"), std::string::npos);
    ASSERT_TRUE(record.session_elapsed);
    EXPECT_DOUBLE_EQ(*record.session_elapsed, 0.5);
    ASSERT_EQ(record.rows.size(), 4u);
    EXPECT_EQ(record.rows[0].symbol, "BIG");
    EXPECT_TRUE(record.rows[0].kept);
    EXPECT_EQ(record.rows[0].rank, 1);
    EXPECT_TRUE(record.rows[0].reason.empty());
    EXPECT_NEAR(*record.rows[0].gap_pct, 10.0, 1e-9);
    EXPECT_NEAR(*record.rows[0].pace, 4.0, 1e-9);
    EXPECT_EQ(record.rows[1].symbol, "SMALL");
    EXPECT_EQ(record.rows[1].rank, 2);
    EXPECT_EQ(record.rows[2].symbol, "CHEAP");
    EXPECT_FALSE(record.rows[2].kept);
    EXPECT_FALSE(record.rows[2].rank);
    EXPECT_EQ(record.rows[2].reason, "price under 5 (2)");
    EXPECT_EQ(record.rows[2].last, D("2"));  // the quote it saw
    EXPECT_NEAR(*record.rows[2].change_pct, 100.0, 1e-9);
    EXPECT_EQ(record.rows[3].symbol, "GONE");
    EXPECT_EQ(record.rows[3].reason, "no quote");
    EXPECT_FALSE(record.rows[3].last);
}

TEST(RunScreenTest, AScreenThatCannotBeSavedFailsAfterItIsPrinted) {
    FakeSource fake;
    fake.quotes = {Quote("A", "51", "50")};
    auto source = fake.Source();
    source.store = [](const db::ScreenRecord&) -> types::Result<std::int64_t> {
        return types::MakeError(types::ErrorCategory::kNetwork, "db down");
    };
    ScreenOptions opts;
    opts.no_movers = true;
    opts.symbols = {"A"};
    std::ostringstream out;
    EXPECT_EQ(RunScreen(opts, source, out), 1);
    EXPECT_NE(out.str().find("1 kept"), std::string::npos);
    EXPECT_EQ(out.str().find("Saved as"), std::string::npos);
}

}  // namespace
}  // namespace kestrel::app
