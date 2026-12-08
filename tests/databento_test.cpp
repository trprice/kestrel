#include <arpa/inet.h>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "db_fixture.hpp"
#include "error_lines.hpp"
#include "kestrel/backtest/backtest.hpp"
#include "kestrel/data/databento_client.hpp"
#include "kestrel/data/databento_data_source.hpp"
#include "kestrel/db/bar_store.hpp"
#include "kestrel/db/databento_import_store.hpp"
#include "kestrel/db/market_trade_store.hpp"
#include "kestrel/db/quote_store.hpp"
#include "kestrel/strategy/ma_crossover.hpp"
#include "kestrel/util/hmac.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using types::Side;
using types::Timeframe;

class FakeHttp : public net::HttpClient {
   public:
    std::vector<net::HttpRequest> requests;
    std::vector<types::Result<net::HttpResponse>> responses;

    types::Result<net::HttpResponse> Send(
        const net::HttpRequest& request) override {
        requests.push_back(request);
        if (responses.empty()) {
            return types::MakeError(types::ErrorCategory::kInternal,
                                    "no canned HTTP response");
        }
        auto next = std::move(responses.front());
        responses.erase(responses.begin());
        return next;
    }
};

types::Timestamp T(const char* iso) { return *types::ParseTimestamp(iso); }

std::shared_ptr<const types::MarketHours> UsHours(bool extended) {
    return std::make_shared<const types::MarketHours>(
        std::make_shared<const types::UsEquityCalendar>(), extended);
}

TEST(DatabentoClientTest, GetCostGetRangeAndDatasetEndSendExpectedParameters) {
    auto http = std::make_shared<FakeHttp>();
    http->responses.push_back(net::HttpResponse{
        200,
        "{\"start\":\"2018-05-01T00:00:00Z\",\"end\":\"2025-01-03T18:00:00Z\","
        "\"schema\":{\"ohlcv-1m\":{\"end\":\"2025-01-03T17:45:00.000000000Z\"}}"
        "}",
        {}});
    http->responses.push_back(net::HttpResponse{200, "1.5e-2", {}});
    http->responses.push_back(net::HttpResponse{
        200,
        "ts_event,rtype,publisher_id,instrument_id,open,high,low,close,volume,"
        "symbol\n",
        {}});

    data::DatabentoClient::Options opts;
    opts.rest_base_url = "https://hist.databento.com/";
    opts.sleeper = [](std::chrono::milliseconds) {};
    data::DatabentoClient client("db-test-key", http, opts);

    auto avail_end =
        client.GetDatasetEnd("EQUS.MINI", data::DatabentoSchema::kOhlcv1m);
    ASSERT_OK(avail_end);
    EXPECT_EQ(*avail_end, T("2025-01-03T17:45:00Z"));
    ASSERT_EQ(http->requests.size(), 1u);
    EXPECT_EQ(http->requests[0].method, net::HttpMethod::kGet);
    EXPECT_EQ(
        http->requests[0].url,
        "https://hist.databento.com/v0/metadata.get_dataset_range?dataset="
        "EQUS.MINI");
    EXPECT_TRUE(http->requests[0].body.empty());
    EXPECT_EQ(http->requests[0].headers.at("Authorization"),
              "Basic " + util::Base64Encode("db-test-key:"));

    data::DatabentoClient::RangeRequest req;
    req.dataset = "EQUS.MINI";
    req.schema = data::DatabentoSchema::kOhlcv1m;
    req.symbols = {"SPY", "BRK.B"};
    req.start = T("2025-01-02");
    req.end = T("2025-01-03");

    auto cost = client.GetCost(req);
    ASSERT_OK(cost);
    EXPECT_EQ(*cost, D("0.015"));

    ASSERT_EQ(http->requests.size(), 2u);
    const auto& cost_req = http->requests[1];
    EXPECT_EQ(cost_req.method, net::HttpMethod::kPost);
    EXPECT_EQ(cost_req.url, "https://hist.databento.com/v0/metadata.get_cost");
    EXPECT_EQ(cost_req.headers.at("Authorization"),
              "Basic " + util::Base64Encode("db-test-key:"));
    EXPECT_NE(cost_req.body.find("dataset=EQUS.MINI"), std::string::npos);
    EXPECT_NE(cost_req.body.find("symbols=SPY%2CBRK.B"), std::string::npos);
    EXPECT_NE(cost_req.body.find("stype_in=raw_symbol"), std::string::npos);

    auto csv = client.GetRangeCsv(req);
    ASSERT_OK(csv);
    ASSERT_EQ(http->requests.size(), 3u);
    const auto& range_req = http->requests[2];
    EXPECT_EQ(range_req.url,
              "https://hist.databento.com/v0/timeseries.get_range");
    EXPECT_NE(range_req.body.find("encoding=csv"), std::string::npos);
    EXPECT_NE(range_req.body.find("pretty_px=false"), std::string::npos);
    EXPECT_NE(range_req.body.find("pretty_ts=false"), std::string::npos);
    EXPECT_NE(range_req.body.find("map_symbols=true"), std::string::npos);
    EXPECT_NE(range_req.body.find("compression=none"), std::string::npos);

    // ohlcv-1d batches up to 365 days into a single HTTP fetch (1 cost call +
    // 1 range call = 2 HTTP requests across 124 trading days) rather than one
    // request per session.
    http->requests.clear();
    http->responses.push_back(net::HttpResponse{200, "0.02", {}});
    http->responses.push_back(net::HttpResponse{
        200, "ts_event,open,high,low,close,volume,symbol\n", {}});
    data::DatabentoHttpOptions d_opts;
    d_opts.schema = data::DatabentoSchema::kOhlcv1d;
    d_opts.symbols = {"SPY"};
    d_opts.from = T("2024-01-02");
    d_opts.to = T("2024-07-01");
    d_opts.now = T("2025-01-10");
    d_opts.hours = UsHours(false);
    d_opts.max_cost = D("1.00");
    auto daily_plan = data::ImportDatabentoHttp(client, d_opts);
    ASSERT_OK(daily_plan);
    EXPECT_EQ(daily_plan->slices_planned, 124u);
    EXPECT_FALSE(daily_plan->cost_is_upper_bound);
    EXPECT_EQ(http->requests.size(), 2u);
}

TEST(DatabentoClientTest, RetriesRateLimitExplainsAvailableEndAndRefusesPairs) {
    auto http = std::make_shared<FakeHttp>();
    http->responses.push_back(std::unexpected(
        net::ErrorFromHttpStatus({429, "slow down", {{"Retry-After", "1"}}})));
    http->responses.push_back(net::HttpResponse{200, "0.25", {}});
    http->responses.push_back(std::unexpected(net::ErrorFromHttpStatus(
        {422, "{\"detail\":\"data_end_after_available_end\"}", {}})));

    data::DatabentoClient::Options opts;
    opts.sleeper = [](std::chrono::milliseconds) {};
    data::DatabentoClient client("k", http, opts);

    data::DatabentoClient::RangeRequest req;
    req.symbols = {"SPY"};
    req.start = T("2025-01-02");
    req.end = T("2025-01-03");
    auto cost = client.GetCost(req);
    ASSERT_OK(cost);
    EXPECT_EQ(*cost, D("0.25"));
    EXPECT_EQ(http->requests.size(), 2u);

    auto lag = client.GetRangeCsv(req);
    ASSERT_FALSE(lag.has_value());
    EXPECT_NE(lag.error().message.find("lags real-time"), std::string::npos);

    req.symbols = {"BTC/USD"};
    auto bad = client.GetCost(req);
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().category, types::ErrorCategory::kUnsupported);
}

TEST(DatabentoClientTest, GetRangeIsNotResentAfterATimeoutButGetCostIs) {
    auto http = std::make_shared<FakeHttp>();
    // get_cost: a timeout, then the answer.
    http->responses.push_back(
        types::MakeError(types::ErrorCategory::kTimeout, "timed out"));
    http->responses.push_back(net::HttpResponse{200, "0.10", {}});
    // get_range: a timeout, which may have delivered the data: not resent.
    http->responses.push_back(
        types::MakeError(types::ErrorCategory::kTimeout, "timed out"));
    // get_range: a server error delivered nothing: resent.
    http->responses.push_back(
        std::unexpected(net::ErrorFromHttpStatus({503, "busy", {}})));
    http->responses.push_back(net::HttpResponse{
        200, "ts_event,open,high,low,close,volume,symbol\n", {}});

    data::DatabentoClient::Options opts;
    opts.sleeper = [](std::chrono::milliseconds) {};
    data::DatabentoClient client("k", http, opts);
    data::DatabentoClient::RangeRequest req;
    req.symbols = {"SPY"};
    req.start = T("2025-01-02");
    req.end = T("2025-01-03");

    auto cost = client.GetCost(req);
    ASSERT_OK(cost);
    EXPECT_EQ(http->requests.size(), 2u);

    auto timed_out = client.GetRangeCsv(req);
    ASSERT_FALSE(timed_out.has_value());
    EXPECT_EQ(timed_out.error().category, types::ErrorCategory::kTimeout);
    EXPECT_NE(timed_out.error().message.find("not sent again"),
              std::string::npos);
    EXPECT_EQ(http->requests.size(), 3u);

    auto resent = client.GetRangeCsv(req);
    ASSERT_OK(resent);
    EXPECT_EQ(http->requests.size(), 5u);
}

TEST(DatabentoClientTest, LedgerRecordsARollupOnlyOverItsWholeBuckets) {
    // An import ending mid-bucket (11:17 New York time) emits no 11:00-11:30
    // 30m bar, so the ledger records rollup:30m only to 11:00 (16:00Z), and a
    // later import covering the rest still makes that bucket.
    auto http = std::make_shared<FakeHttp>();
    http->responses.push_back(net::HttpResponse{200, "0.10", {}});
    std::ostringstream csv;
    csv << "ts_event,open,high,low,close,volume,symbol\n";
    const types::Timestamp open = T("2025-01-02T14:30:00Z");
    for (int m = 0; m < 107; ++m) {  // 14:30 to 16:16
        csv << types::ToEpochMillis(open + std::chrono::minutes(m)) *
                   1'000'000LL
            << ",580000000000,581000000000,579000000000,580500000000,100,SPY\n";
    }
    http->responses.push_back(net::HttpResponse{200, csv.str(), {}});
    data::DatabentoClient::Options c_opts;
    c_opts.sleeper = [](std::chrono::milliseconds) {};
    data::DatabentoClient client("k", http, c_opts);

    std::vector<std::pair<std::string, data::DatabentoHttpOptions::Interval>>
        recorded;
    std::size_t rollup_bars = 0;
    data::DatabentoHttpOptions opts;
    opts.schema = data::DatabentoSchema::kOhlcv1m;
    opts.symbols = {"SPY"};
    opts.rollups = {Timeframe::kM30};
    opts.from = open;
    opts.to = T("2025-01-02T16:17:00Z");
    opts.now = T("2025-01-10");
    opts.hours = UsHours(false);
    opts.max_cost = D("1");
    opts.sinks.on_bars =
        [&](const types::Symbol&, Timeframe tf,
            std::span<const types::Bar> bars) -> types::Result<void> {
        if (tf == Timeframe::kM30) {
            rollup_bars += bars.size();
        }
        return {};
    };
    opts.record_imported =
        [&](const types::Symbol&, std::span<const std::string> targets,
            std::span<const data::DatabentoHttpOptions::Interval> slices)
        -> types::Result<void> {
        for (const auto& target : targets) {
            for (const auto& slice : slices) {
                recorded.emplace_back(target, slice);
            }
        }
        return {};
    };
    auto result = data::ImportDatabentoHttp(client, opts);
    ASSERT_OK(result);
    EXPECT_EQ(rollup_bars, 3u);  // 14:30, 15:00, 15:30
    ASSERT_EQ(recorded.size(), 2u);
    EXPECT_EQ(recorded[0].first, "ohlcv-1m");
    EXPECT_EQ(recorded[0].second.first, open);
    EXPECT_EQ(recorded[0].second.second, T("2025-01-02T16:17:00Z"));
    EXPECT_EQ(recorded[1].first, "rollup:30m");
    EXPECT_EQ(recorded[1].second.first, open);
    EXPECT_EQ(recorded[1].second.second, T("2025-01-02T16:00:00Z"));
}

TEST(DatabentoCsvTest, ParsesFixedPointOhlcvFiltersHoursAndRollsUpMultiSymbol) {
    // 2025-01-02 is Thursday (EST = UTC-5): regular open 14:30Z, close 21:00Z.
    const std::string csv =
        "ts_event,rtype,publisher_id,instrument_id,open,high,low,close,volume,"
        "symbol\r\n"
        // Pre-market bar at 13:00Z (08:00 ET): skipped when regular-only.
        "1735822800000000000,33,1,10,588000000000,588500000000,587900000000,"
        "588100000000,500,SPY\r\n"
        // Unconfigured symbol MSFT: skipped.
        "1735828200000000000,33,1,11,420000000000,421000000000,419500000000,"
        "420500000000,300,MSFT\r\n"
        // Duplicate 14:30Z bar (first stale row, then updated row): both base
        // 1m and 5m rollup must reflect the second row, not the first.
        "1735828200000000000,33,1,10,570000000000,571000000000,570000000000,"
        "570500000000,9999,SPY\r\n"
        "1735828200000000000,33,1,10,589000000000,589500000000,588800000000,"
        "589250000000,1000,SPY\r\n"
        "1735828200000000000,33,1,12,510000000000,510500000000,509750000000,"
        "510250000000,800,QQQ\r\n"
        "ts_event,rtype,publisher_id,instrument_id,open,high,low,close,volume,"
        "symbol\r\n"
        "1735828260000000000,33,1,10,589250000000,590000000000,589100000000,"
        "589800000000,1200,SPY\r\n"
        "1735828380000000000,33,1,10,589800000000,589900000000,588500000000,"
        "588700000000,900,SPY\r\n"
        "1735828500000000000,33,1,10,588700000000,589100000000,588600000000,"
        "589000000000,600,SPY\r\n";

    data::DatabentoParseOptions opts;
    opts.schema = data::DatabentoSchema::kOhlcv1m;
    opts.symbols = {"SPY", "QQQ"};
    opts.rollups = {Timeframe::kM5};
    opts.hours = UsHours(/*extended=*/false);
    opts.now = T("2025-01-03");

    std::map<std::pair<types::Symbol, Timeframe>, std::vector<types::Bar>> out;
    data::DatabentoCallbacks cb;
    cb.on_bars = [&](const types::Symbol& s, Timeframe tf,
                     std::span<const types::Bar> batch) -> types::Result<void> {
        auto& dst = out[{s, tf}];
        dst.insert(dst.end(), batch.begin(), batch.end());
        return {};
    };

    std::istringstream stream(csv);
    auto stats = data::ParseDatabentoCsv(stream, opts, cb);
    ASSERT_OK(stats);
    EXPECT_EQ(stats->rows_read, 8u);
    EXPECT_EQ(stats->skipped_symbol, 1u);
    EXPECT_EQ(stats->skipped_outside, 1u);
    EXPECT_EQ(stats->bars, 5u);
    EXPECT_EQ(stats->rollup_bars, 3u);

    const auto& spy_1m = out[{"SPY", Timeframe::kM1}];
    ASSERT_EQ(spy_1m.size(), 4u);
    EXPECT_EQ(spy_1m[0].open, D("589"));
    EXPECT_EQ(spy_1m[0].volume, D("1000"));

    const auto& spy_5m = out[{"SPY", Timeframe::kM5}];
    ASSERT_EQ(spy_5m.size(), 2u);
    EXPECT_EQ(spy_5m[0].open_time, T("2025-01-02T14:30:00Z"));
    EXPECT_EQ(spy_5m[0].open, D("589"));
    EXPECT_EQ(spy_5m[0].high, D("590"));
    EXPECT_EQ(spy_5m[0].low, D("588.5"));
    EXPECT_EQ(spy_5m[0].close, D("588.7"));
    EXPECT_EQ(spy_5m[0].volume, D("3100"));  // 1000 + 1200 + 900, not 9999

    // Partial rollup buckets cut by `[from, to)` are dropped rather than
    // emitted as incomplete 5m bars.
    out.clear();
    opts.from = T("2025-01-02T14:31:00Z");  // cuts [14:30, 14:35)
    opts.to = T("2025-01-02T14:38:00Z");    // cuts [14:35, 14:40)
    std::istringstream clipped(csv);
    auto clipped_stats = data::ParseDatabentoCsv(clipped, opts, cb);
    ASSERT_OK(clipped_stats);
    EXPECT_EQ(clipped_stats->bars, 3u);
    EXPECT_EQ(clipped_stats->rollup_bars, 0u);
    EXPECT_TRUE((out[{"SPY", Timeframe::kM5}].empty()));
}

TEST(DatabentoCsvTest, HourlyBarsKeepOpeningHalfHourAndDailyBarsSkipHolidays) {
    // 2025-01-02 EST: RTH is 14:30Z..21:00Z. The 14:00Z (09:00 ET) hourly bar
    // overlaps 14:30Z..15:00Z and must be kept; 13:00Z and 21:00Z must not.
    const std::string h1_csv =
        "ts_event,open,high,low,close,volume,symbol\n"
        "2025-01-02T13:00:00Z,588.0,589.0,587.0,588.5,100,SPY\n"
        "2025-01-02T14:00:00Z,589.0,591.0,588.0,590.5,5000,SPY\n"
        "2025-01-02T20:00:00Z,590.0,592.0,589.0,591.0,4000,SPY\n"
        "2025-01-02T21:00:00Z,591.0,592.0,590.0,591.2,200,SPY\n";

    data::DatabentoParseOptions opts;
    opts.schema = data::DatabentoSchema::kOhlcv1h;
    opts.symbols = {"SPY"};
    opts.hours = UsHours(false);
    opts.from = T("2025-01-02T14:30:00Z");
    opts.to = T("2025-01-02T21:00:00Z");
    opts.now = T("2025-01-03");

    Timeframe expected_tf = Timeframe::kH1;
    std::vector<types::Bar> bars;
    data::DatabentoCallbacks cb;
    cb.on_bars = [&](const types::Symbol&, Timeframe tf,
                     std::span<const types::Bar> batch) -> types::Result<void> {
        EXPECT_EQ(tf, expected_tf);
        bars.insert(bars.end(), batch.begin(), batch.end());
        return {};
    };
    {
        std::istringstream s(h1_csv);
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    ASSERT_EQ(bars.size(), 2u);
    EXPECT_EQ(bars[0].open_time, T("2025-01-02T14:00:00Z"));
    EXPECT_EQ(bars[1].open_time, T("2025-01-02T20:00:00Z"));

    // Daily: 2025-01-01 is closed, 2025-01-02 is open, 2025-01-03 is forming.
    bars.clear();
    expected_tf = Timeframe::kD1;
    opts.schema = data::DatabentoSchema::kOhlcv1d;
    opts.symbols = {"SPY", "BRK.B"};
    opts.from.reset();
    opts.to.reset();
    opts.now = T("2025-01-03T18:00:00Z");
    const std::string d1_csv =
        "ts_event,open,high,low,close,volume,symbol\n"
        "2025-01-01T00:00:00Z,585.0,586.0,584.0,585.5,1000,SPY\n"
        "2025-01-02T00:00:00Z,589.0,591.25,588.0,590.5,500000,\"BRK.B\"\n"
        "2025-01-03T00:00:00Z,590.5,592.0,590.0,591.0,200000,BRK.B\n";
    {
        std::istringstream s(d1_csv);
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars[0].open_time, T("2025-01-02"));
}

TEST(DatabentoCsvTest, ParsesQuotesAndTradesPreservingSeqAndCalendarDate) {
    const std::string bbo_csv =
        "ts_recv,ts_event,price,size,side,bid_px_00,ask_px_00,bid_sz_00,"
        "ask_sz_00,symbol\n"
        "1735828201000000000,18446744073709551615,9223372036854775807,0,N,"
        "589100000000,9223372036854775807,200,0,SPY\n"
        "1735828201000000000,1735828200999000000,589150000000,50,B,"
        "589100000000,589200000000,200,150,SPY\n"
        // Concatenated earlier day (>1h jump backward) resets NextId cleanly.
        "1735741801000000000,1735741801000000000,585000000000,10,A,"
        "584900000000,585100000000,100,100,SPY\n";

    data::DatabentoParseOptions opts;
    opts.schema = data::DatabentoSchema::kBbo1s;
    opts.symbols = {"SPY"};
    opts.hours = types::MarketHours::AlwaysOpen();
    opts.now = T("2025-01-10");

    std::vector<types::Quote> quotes;
    data::DatabentoCallbacks cb;
    cb.on_quotes =
        [&](std::span<const types::Quote> batch) -> types::Result<void> {
        quotes.insert(quotes.end(), batch.begin(), batch.end());
        return {};
    };
    {
        std::istringstream s(bbo_csv);
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    ASSERT_EQ(quotes.size(), 3u);
    EXPECT_EQ(quotes[0].seq, 1735828201000000000LL);
    EXPECT_EQ(quotes[1].seq, 1735828201000000001LL);
    EXPECT_EQ(quotes[2].seq, 1735741801000000000LL);

    // A burst straddling the session open: two pre-open rows in the
    // nanosecond before it, then a row at the open. The open row's seq is its
    // own timestamp whether the pre-open rows are filtered out, kept, or (in
    // an HTTP slice starting at the open) never sent: they are in another
    // millisecond.
    const std::string burst_csv =
        "ts_recv,bid_px_00,ask_px_00,bid_sz_00,ask_sz_00,symbol\n"
        "1735828199999999999,589000000000,589100000000,10,10,SPY\n"
        "1735828199999999999,589000000000,589100000000,10,10,SPY\n"
        "1735828200000000000,589000000000,589100000000,10,10,SPY\n";
    quotes.clear();
    opts.hours = UsHours(false);
    {
        std::istringstream s(burst_csv);
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    ASSERT_EQ(quotes.size(), 1u);
    EXPECT_EQ(quotes[0].seq, 1735828200000000000LL);

    std::vector<types::Quote> unfiltered;
    cb.on_quotes =
        [&](std::span<const types::Quote> batch) -> types::Result<void> {
        unfiltered.insert(unfiltered.end(), batch.begin(), batch.end());
        return {};
    };
    opts.hours = types::MarketHours::AlwaysOpen();
    {
        std::istringstream s(burst_csv);
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    ASSERT_EQ(unfiltered.size(), 3u);
    EXPECT_EQ(unfiltered[0].seq, 1735828199999999999LL);
    EXPECT_EQ(unfiltered[1].seq, 1735828200000000000LL);  // moved up
    EXPECT_EQ(unfiltered[2].seq, quotes[0].seq);

    // Only the open row, as an HTTP slice from the open sends it: the same seq.
    std::vector<types::Quote> sliced;
    cb.on_quotes =
        [&](std::span<const types::Quote> batch) -> types::Result<void> {
        sliced.insert(sliced.end(), batch.begin(), batch.end());
        return {};
    };
    {
        std::istringstream s(
            "ts_recv,bid_px_00,ask_px_00,bid_sz_00,ask_sz_00,symbol\n"
            "1735828200000000000,589000000000,589100000000,10,10,SPY\n");
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    ASSERT_EQ(sliced.size(), 1u);
    EXPECT_EQ(sliced[0].seq, quotes[0].seq);

    // mbp-1 with extended hours in winter: 19:30 ET is 00:30Z the next UTC day,
    // which is still the same New York trading date, so `last` carries across
    // 00:00Z.
    quotes.clear();
    cb.on_quotes =
        [&](std::span<const types::Quote> batch) -> types::Result<void> {
        quotes.insert(quotes.end(), batch.begin(), batch.end());
        return {};
    };
    opts.schema = data::DatabentoSchema::kMbp1;
    opts.hours = UsHours(/*extended=*/true);
    const std::string mbp_csv =
        "ts_recv,ts_event,action,side,price,size,bid_px_00,ask_px_00,"
        "bid_sz_00,ask_sz_00,symbol\n"
        "2025-01-02T23:55:00.000000000Z,2025-01-02T23:55:00.000000000Z,T,A,"
        "589.100000000,25,589.100000000,589.200000000,100,100,SPY\n"
        "2025-01-03T00:30:00.000000000Z,2025-01-03T00:30:00.000000000Z,A,B,"
        "585.000000000,500,589.120000000,589.200000000,150,100,SPY\n";
    {
        std::istringstream s(mbp_csv);
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    ASSERT_EQ(quotes.size(), 2u);
    EXPECT_EQ(quotes[1].last, D("589.1"));
    EXPECT_EQ(quotes[1].last_taker_side, Side::kSell);

    // trades: non-'T' action rows are ignored; 'N' uses the tick rule.
    opts.schema = data::DatabentoSchema::kTrades;
    opts.hours = UsHours(false);
    std::vector<types::MarketTrade> trades;
    cb.on_trades =
        [&](const types::Symbol&,
            std::span<const types::MarketTrade> batch) -> types::Result<void> {
        trades.insert(trades.end(), batch.begin(), batch.end());
        return {};
    };
    const std::string trades_csv =
        "ts_recv,ts_event,action,price,size,side,symbol\n"
        "1735828201000000000,1735828201000000000,T,589100000000,100,B,SPY\n"
        "1735828201500000000,1735828201500000000,C,0,0,N,SPY\n"
        "1735828202000000000,1735828202000000000,T,589050000000,40,N,SPY\n";
    {
        std::istringstream s(trades_csv);
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[1].taker_side, Side::kSell);

    // Records come in ts_recv order; ts_event can step back between them. The
    // IDs follow ts_recv, so the three trades get their own receive times.
    trades.clear();
    const std::string unordered_csv =
        "ts_recv,ts_event,action,price,size,side,symbol\n"
        "1735828203000001000,1735828203000000000,T,589100000000,10,B,SPY\n"
        "1735828203000002000,1735828203000001500,T,589100000000,20,B,SPY\n"
        "1735828203000003000,1735828203000000500,T,589100000000,30,B,SPY\n";
    {
        std::istringstream s(unordered_csv);
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    ASSERT_EQ(trades.size(), 3u);
    EXPECT_EQ(trades[0].trade_id, 1735828203000001000LL);
    EXPECT_EQ(trades[1].trade_id, 1735828203000002000LL);
    EXPECT_EQ(trades[2].trade_id, 1735828203000003000LL);

    // Without ts_recv, ts_event steps back within a millisecond: the third
    // trade, at the first one's time, is moved up past the IDs before it.
    trades.clear();
    const std::string event_only_csv =
        "ts_event,action,price,size,side,symbol\n"
        "1735828204000000000,T,589100000000,10,B,SPY\n"
        "1735828204000001000,T,589100000000,20,B,SPY\n"
        "1735828204000000000,T,589100000000,30,B,SPY\n";
    {
        std::istringstream s(event_only_csv);
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    ASSERT_EQ(trades.size(), 3u);
    EXPECT_EQ(trades[0].trade_id, 1735828204000000000LL);
    EXPECT_EQ(trades[1].trade_id, 1735828204000001000LL);
    EXPECT_EQ(trades[2].trade_id, 1735828204000001001LL);

    // A trade whose ts_event is before a slice's edge and ts_recv after it
    // belongs to the later slice, as the request's range selects on ts_recv:
    // kept there, and not in the slice before.
    const std::string edge_csv =
        "ts_recv,ts_event,action,price,size,side,symbol\n"
        "1735830000000000500,1735829999999999900,T,589100000000,10,B,SPY\n";
    trades.clear();
    opts.from = T("2025-01-02T15:00:00Z");
    opts.to = T("2025-01-02T16:00:00Z");
    {
        std::istringstream s(edge_csv);
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    EXPECT_EQ(trades.size(), 1u);
    trades.clear();
    opts.from = T("2025-01-02T14:30:00Z");
    opts.to = T("2025-01-02T15:00:00Z");
    {
        std::istringstream s(edge_csv);
        ASSERT_OK(data::ParseDatabentoCsv(s, opts, cb));
    }
    EXPECT_TRUE(trades.empty());
}

TEST(DatabentoCsvTest, RejectsMalformedAndMultiPublisherInputs) {
    auto parse = [](data::DatabentoSchema schema, const std::string& csv,
                    std::vector<Timeframe> rollups = {}) {
        data::DatabentoParseOptions opts;
        opts.schema = schema;
        opts.symbols = {"SPY"};
        opts.rollups = std::move(rollups);
        opts.now = T("2025-01-10");
        std::istringstream s(csv);
        return data::ParseDatabentoCsv(s, opts, {});
    };

    auto multi_pub =
        parse(data::DatabentoSchema::kOhlcv1m,
              "ts_event,publisher_id,open,high,low,close,volume,symbol\n"
              "1735828200000000000,1,589000000000,590000000000,588000000000,"
              "589000000000,100,SPY\n"
              "1735828200000000000,2,589000000000,590000000000,588000000000,"
              "589000000000,100,SPY\n");
    ASSERT_FALSE(multi_pub.has_value());
    EXPECT_NE(multi_pub.error().message.find("publisher_id"),
              std::string::npos);

    auto out_of_order =
        parse(data::DatabentoSchema::kOhlcv1m,
              "ts_event,open,high,low,close,volume,symbol\n"
              "1735828260000000000,589000000000,590000000000,588000000000,"
              "589000000000,100,SPY\n"
              "1735828200000000000,589000000000,590000000000,588000000000,"
              "589000000000,100,SPY\n",
              {Timeframe::kM5});
    ASSERT_FALSE(out_of_order.has_value());
    EXPECT_NE(out_of_order.error().message.find("chronological"),
              std::string::npos);

    auto mixed = parse(
        data::DatabentoSchema::kOhlcv1m,
        "ts_event,open,high,low,close,volume,symbol\n"
        "1735828200000000000,589000000000,590.0,588000000000,589000000000,100,"
        "SPY\n");
    ASSERT_FALSE(mixed.has_value());
    EXPECT_NE(mixed.error().message.find("fixed-point"), std::string::npos);

    EXPECT_FALSE(parse(data::DatabentoSchema::kOhlcv1m,
                       "ts_event,open,high,low,close,volume,\"symbol\n"));
    EXPECT_FALSE(
        parse(data::DatabentoSchema::kOhlcv1m,
              "ts_event,open,high,low,close,volume,symbol\n"
              "1735828200000000000,589.0,590.0,588.0,589.0,100,\"SPY\"bad\n"));
    EXPECT_FALSE(parse(data::DatabentoSchema::kMbp1,
                       "ts_recv,bid_px_00,ask_px_00,bid_sz_00,ask_sz_00\n"));
    EXPECT_FALSE(
        data::ValidateDatabentoRollups(data::DatabentoSchema::kOhlcv1h,
                                       std::vector<Timeframe>{Timeframe::kH2}));
}

TEST(DatabentoClientTest,
     ConflictTargetsAndPlannedSpansCoverDestinationsAndSessions) {
    EXPECT_EQ(data::DatabentoConflictTargets(
                  data::DatabentoSchema::kOhlcv1m,
                  std::vector<Timeframe>{Timeframe::kM5, Timeframe::kH1}),
              (std::vector<std::string>{"ohlcv-1m", "rollup:1m", "ohlcv-5m",
                                        "rollup:5m", "ohlcv-1h", "rollup:1h"}));
    EXPECT_EQ(
        data::DatabentoConflictTargets(data::DatabentoSchema::kOhlcv1h, {}),
        (std::vector<std::string>{"ohlcv-1h", "rollup:1h"}));
    EXPECT_EQ(
        data::DatabentoConflictTargets(data::DatabentoSchema::kOhlcv1d, {}),
        (std::vector<std::string>{"ohlcv-1d", "rollup:1d"}));
    for (const auto schema :
         {data::DatabentoSchema::kBbo1s, data::DatabentoSchema::kBbo1m,
          data::DatabentoSchema::kTbbo, data::DatabentoSchema::kMbp1}) {
        EXPECT_EQ(data::DatabentoConflictTargets(schema, {}),
                  (std::vector<std::string>{"bbo-1s", "bbo-1m", "tbbo",
                                            "mbp-1"}));
    }
    EXPECT_EQ(
        data::DatabentoConflictTargets(data::DatabentoSchema::kTrades, {}),
        (std::vector<std::string>{"trades"}));

    // 2025-02-01 is Saturday (00:00Z is Friday Jan 31 19:00 ET): RTH has no
    // open sessions before Monday Feb 3 14:30Z, while extended hours includes
    // the final hour [00:00Z, 01:00Z) of Friday's extended session.
    EXPECT_TRUE(
        data::DatabentoPlannedSpans(data::DatabentoSchema::kOhlcv1m,
                                    T("2025-02-01"), T("2025-02-03"),
                                    UsHours(false))
            .empty());
    const auto ext_weekend = data::DatabentoPlannedSpans(
        data::DatabentoSchema::kOhlcv1m, T("2025-02-01"), T("2025-02-03"),
        UsHours(true));
    ASSERT_EQ(ext_weekend.size(), 1u);
    EXPECT_EQ(ext_weekend[0].first, T("2025-02-01T00:00:00Z"));
    EXPECT_EQ(ext_weekend[0].second, T("2025-02-01T01:00:00Z"));

    // ohlcv-1h floors the 09:30 (14:30Z) open to 14:00Z; tick schemas coalesce
    // sub-session chunks back to the session's [14:30Z, 21:00Z) span.
    const auto h1_mon = data::DatabentoPlannedSpans(
        data::DatabentoSchema::kOhlcv1h, T("2025-02-03"), T("2025-02-04"),
        UsHours(false));
    ASSERT_EQ(h1_mon.size(), 1u);
    EXPECT_EQ(h1_mon[0].first, T("2025-02-03T14:00:00Z"));
    EXPECT_EQ(h1_mon[0].second, T("2025-02-03T21:00:00Z"));

    const auto tbbo_mon = data::DatabentoPlannedSpans(
        data::DatabentoSchema::kTbbo, T("2025-02-03"), T("2025-02-04"),
        UsHours(false));
    ASSERT_EQ(tbbo_mon.size(), 1u);
    EXPECT_EQ(tbbo_mon[0].first, T("2025-02-03T14:30:00Z"));
    EXPECT_EQ(tbbo_mon[0].second, T("2025-02-03T21:00:00Z"));

    // Mid-bar `to` timestamps clip OHLCV planned spans to complete bars only.
    const auto h1_mid = data::DatabentoPlannedSpans(
        data::DatabentoSchema::kOhlcv1h, T("2025-02-03"),
        T("2025-02-03T16:30:00Z"), UsHours(false));
    ASSERT_EQ(h1_mid.size(), 1u);
    EXPECT_EQ(h1_mid[0].first, T("2025-02-03T14:00:00Z"));
    EXPECT_EQ(h1_mid[0].second, T("2025-02-03T16:00:00Z"));

    EXPECT_TRUE(
        data::DatabentoPlannedSpans(data::DatabentoSchema::kOhlcv1h,
                                    T("2025-02-03"), T("2025-02-03T14:45:00Z"),
                                    UsHours(false))
            .empty());

    const auto m1_mid = data::DatabentoPlannedSpans(
        data::DatabentoSchema::kOhlcv1m, T("2025-02-03T14:30:00Z"),
        T("2025-02-03T15:00:30Z"), UsHours(false));
    ASSERT_EQ(m1_mid.size(), 1u);
    EXPECT_EQ(m1_mid[0].first, T("2025-02-03T14:30:00Z"));
    EXPECT_EQ(m1_mid[0].second, T("2025-02-03T15:00:00Z"));
}

class CannedLoopbackHttp {
   public:
    CannedLoopbackHttp() : mListen(::socket(AF_INET, SOCK_STREAM, 0)) {
        if (mListen < 0) {
            return;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        socklen_t len = sizeof addr;
        if (::bind(mListen, reinterpret_cast<sockaddr*>(&addr), sizeof addr) !=
                0 ||
            ::listen(mListen, 8) != 0 ||
            ::getsockname(mListen, reinterpret_cast<sockaddr*>(&addr), &len) !=
                0) {
            ::close(mListen);
            mListen = -1;
            return;
        }
        mPort = ntohs(addr.sin_port);
        mThread = std::thread([this] { Loop(); });
    }

    ~CannedLoopbackHttp() {
        mStopping.store(true);
        if (mListen >= 0) {
            ::shutdown(mListen, SHUT_RDWR);
        }
        if (mThread.joinable()) {
            mThread.join();
        }
        if (mListen >= 0) {
            ::close(mListen);
        }
    }

    std::string BaseUrl() const {
        return "http://127.0.0.1:" + std::to_string(mPort);
    }

    void Enqueue(std::string body, int status = 200) {
        std::lock_guard lock(mMutex);
        mQueue.emplace_back(status, std::move(body));
    }

    std::size_t Seen() const { return mSeen.load(); }
    void ResetSeen() { mSeen.store(0); }

   private:
    void Loop() {
        while (!mStopping.load()) {
            const int fd = ::accept(mListen, nullptr, nullptr);
            if (fd < 0) {
                if (mStopping.load()) {
                    return;
                }
                continue;
            }
            std::string req;
            char buf[4096];
            std::size_t head_end = std::string::npos;
            while ((head_end = req.find("\r\n\r\n")) == std::string::npos) {
                const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
                if (n <= 0) {
                    break;
                }
                req.append(buf, static_cast<std::size_t>(n));
            }
            if (head_end != std::string::npos) {
                std::size_t content_len = 0;
                const std::string head = req.substr(0, head_end);
                for (const char* hdr :
                     {"Content-Length: ", "content-length: "}) {
                    if (const auto at = head.find(hdr);
                        at != std::string::npos) {
                        content_len = std::strtoul(
                            head.c_str() + at + 16, nullptr, 10);
                    }
                }
                while (req.size() < head_end + 4 + content_len) {
                    const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
                    if (n <= 0) {
                        break;
                    }
                    req.append(buf, static_cast<std::size_t>(n));
                }
            }
            ++mSeen;
            int status = 500;
            std::string body = "no canned response";
            {
                std::lock_guard lock(mMutex);
                if (!mQueue.empty()) {
                    status = mQueue.front().first;
                    body = std::move(mQueue.front().second);
                    mQueue.erase(mQueue.begin());
                }
            }
            const std::string reply =
                "HTTP/1.1 " + std::to_string(status) +
                (status == 200 ? " OK\r\n" : " Error\r\n") +
                "Content-Type: text/plain\r\nContent-Length: " +
                std::to_string(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body;
            std::size_t sent = 0;
            while (sent < reply.size()) {
                const ssize_t n = ::send(fd, reply.data() + sent,
                                         reply.size() - sent, MSG_NOSIGNAL);
                if (n <= 0) {
                    break;
                }
                sent += static_cast<std::size_t>(n);
            }
            ::shutdown(fd, SHUT_WR);
            ::close(fd);
        }
    }

    int mListen = -1;
    std::uint16_t mPort = 0;
    std::atomic<bool> mStopping{false};
    std::atomic<std::size_t> mSeen{0};
    std::mutex mMutex;
    std::vector<std::pair<int, std::string>> mQueue;
    std::thread mThread;
};

struct CliOutcome {
    int exit_code = -1;
    std::string output;
};

CliOutcome RunKestrelApp(const std::filesystem::path& app,
                         std::span<const std::string> args) {
    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) != 0) {
        return {-1, "pipe failed"};
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipefd[1]);

    std::vector<std::string> storage;
    storage.reserve(1 + args.size());
    storage.push_back(app.string());
    for (const std::string& arg : args) {
        storage.push_back(arg);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (std::string& s : storage) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    std::vector<std::string> env_storage;
    for (char** e = ::environ; e && *e; ++e) {
        const std::string_view entry(*e);
        if (entry.starts_with("KESTREL_SECRETS_FILE=") ||
            entry.starts_with("KESTREL_DATABASE_") ||
            entry.starts_with("KESTREL_DATABENTO_")) {
            continue;
        }
        env_storage.emplace_back(entry);
    }
    std::vector<char*> envp;
    envp.reserve(env_storage.size() + 1);
    for (std::string& s : env_storage) {
        envp.push_back(s.data());
    }
    envp.push_back(nullptr);

    pid_t pid = 0;
    const int rc = ::posix_spawn(&pid, app.c_str(), &actions, nullptr,
                                 argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    ::close(pipefd[1]);
    if (rc != 0) {
        ::close(pipefd[0]);
        return {-1, "posix_spawn failed"};
    }
    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(pipefd[0], buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipefd[0]);
    int status = 0;
    (void)::waitpid(pid, &status, 0);
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, std::move(out)};
}

class DatabentoDbTest : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!kestrel::testing::DatabaseConfigured()) {
            GTEST_SKIP() << "KESTREL_TEST_DBNAME not set";
        }
        kTestVenue = kestrel::testing::CurrentTestPrefix("databento");
        kAltVenue = kTestVenue + "-equs";
        auto database = kestrel::testing::ConnectTestDatabase();
        ASSERT_OK(database);
        mDatabase = std::move(*database);
        Clean();
    }

    void TearDown() override {
        if (mDatabase) {
            Clean();
        }
    }

    void Clean() {
        for (const char* table :
             {"bars", "quotes", "market_trades", "databento_imports"}) {
            (void)mDatabase->Query(
                std::string("DELETE FROM ") + table +
                    " WHERE venue IN ($1, $2)",
                {kTestVenue, kAltVenue});
        }
    }

    std::string kTestVenue;
    std::string kAltVenue;
    std::shared_ptr<db::Database> mDatabase;
};

TEST_F(DatabentoDbTest, FindsBarsOffAnotherGrid) {
    db::BarStore bar_store(mDatabase);
    db::DatabentoImportStore ledger(mDatabase);
    const auto bar = [](const char* iso) {
        types::Bar b;
        b.open_time = T(iso);
        b.open = b.high = b.low = b.close = D("100");
        b.volume = D("1");
        return b;
    };
    // Rollup 1h bars from the 09:30 open, in winter and in summer time.
    const std::vector<types::Bar> rolled{bar("2025-01-02T14:30:00Z"),
                                         bar("2025-07-01T13:30:00Z")};
    ASSERT_OK(bar_store.Save(kTestVenue, "SPY", Timeframe::kH1, rolled));

    // On the 09:30 grid, in New York time either side of the clock change.
    auto same = ledger.FindOffGridBar(kTestVenue, "SPY", Timeframe::kH1,
                                      9 * 60 + 30, 60);
    ASSERT_OK(same);
    EXPECT_FALSE(same->has_value());
    // Off the hour grid of native ohlcv-1h bars and of extended-hours rollups
    // (from 07:00).
    auto hourly =
        ledger.FindOffGridBar(kTestVenue, "SPY", Timeframe::kH1, 0, 60);
    ASSERT_OK(hourly);
    ASSERT_TRUE(hourly->has_value());
    EXPECT_EQ(**hourly, T("2025-01-02T14:30:00Z"));
    auto extended =
        ledger.FindOffGridBar(kTestVenue, "SPY", Timeframe::kH1, 7 * 60, 60);
    ASSERT_OK(extended);
    EXPECT_TRUE(extended->has_value());
    // Another symbol or timeframe has nothing stored.
    auto other =
        ledger.FindOffGridBar(kTestVenue, "QQQ", Timeframe::kH1, 0, 60);
    ASSERT_OK(other);
    EXPECT_FALSE(other->has_value());
    // Before the anchor: an extended-hours 07:00 bar is off the 09:30 grid.
    ASSERT_OK(
        bar_store.Save(kTestVenue, "IWM", Timeframe::kH1,
                       std::vector<types::Bar>{bar("2025-01-02T12:00:00Z")}));
    auto early = ledger.FindOffGridBar(kTestVenue, "IWM", Timeframe::kH1,
                                       9 * 60 + 30, 60);
    ASSERT_OK(early);
    EXPECT_TRUE(early->has_value());
    auto early_extended =
        ledger.FindOffGridBar(kTestVenue, "IWM", Timeframe::kH1, 7 * 60, 60);
    ASSERT_OK(early_extended);
    EXPECT_FALSE(early_extended->has_value());
    auto two_hours =
        ledger.FindOffGridBar(kTestVenue, "SPY", Timeframe::kH2, 0, 120);
    ASSERT_OK(two_hours);
    EXPECT_FALSE(two_hours->has_value());
}

TEST_F(DatabentoDbTest,
       LedgerTracksSparseAndInterruptedSlicesAndBacktestReplaysData) {
    db::BarStore bar_store(mDatabase);
    db::QuoteStore quote_store(mDatabase);
    db::DatabentoImportStore ledger(mDatabase);

    // 1. Out-of-order day quote imports + re-import idempotency.
    const std::string fri_quotes =
        "ts_recv,ts_event,bid_px_00,ask_px_00,bid_sz_00,ask_sz_00,symbol\n"
        "2025-01-03T14:30:01.000000000Z,2025-01-03T14:30:01.000000000Z,"
        "591.000000000,591.020000000,100,100,SPY\n";
    const std::string thu_quotes =
        "ts_recv,ts_event,bid_px_00,ask_px_00,bid_sz_00,ask_sz_00,symbol\n"
        "2025-01-02T14:30:01.000000000Z,2025-01-02T14:30:01.000000000Z,"
        "589.000000000,589.020000000,100,100,SPY\n"
        "2025-01-02T15:00:01.000000000Z,2025-01-02T15:00:01.000000000Z,"
        "590.000000000,590.020000000,100,100,SPY\n";

    data::DatabentoParseOptions q_opts;
    q_opts.schema = data::DatabentoSchema::kBbo1s;
    q_opts.venue = kTestVenue;
    q_opts.symbols = {"SPY"};
    q_opts.hours = UsHours(false);
    q_opts.now = T("2025-01-10");

    std::size_t saved_quotes = 0;
    data::DatabentoCallbacks cb;
    cb.on_quotes =
        [&](std::span<const types::Quote> batch) -> types::Result<void> {
        auto n = quote_store.Save(batch);
        if (!n) {
            return std::unexpected(n.error());
        }
        saved_quotes += *n;
        return {};
    };
    {
        std::istringstream s(fri_quotes);
        ASSERT_OK(data::ParseDatabentoCsv(s, q_opts, cb));
    }
    {
        std::istringstream s(thu_quotes);
        ASSERT_OK(data::ParseDatabentoCsv(s, q_opts, cb));
    }
    {
        std::istringstream s(thu_quotes);
        ASSERT_OK(data::ParseDatabentoCsv(s, q_opts, cb));
    }
    EXPECT_EQ(saved_quotes, 3u);

    auto loaded =
        quote_store.Load(kTestVenue, "SPY", T("2025-01-02"), T("2025-01-04"));
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 3u);
    EXPECT_EQ((*loaded)[0].bid, D("589"));
    EXPECT_EQ((*loaded)[1].bid, D("590"));
    EXPECT_EQ((*loaded)[2].bid, D("591"));

    // 2. Import Thursday 2025-01-02 1m + 30m bars (with a duplicate first row)
    // and record Thursday in `databento_imports`.
    std::ostringstream thu_bars;
    thu_bars << "ts_event,open,high,low,close,volume,symbol\n"
             << "1735828200000000000,570000000000,571000000000,570000000000,"
                "570500000000,10,SPY\n";
    const types::Timestamp thu_open = T("2025-01-02T14:30:00Z");
    for (int m = 0; m < 390; ++m) {
        const auto t = thu_open + std::chrono::minutes(m);
        const std::int64_t px = (580 + (m / 30)) * 1'000'000'000LL;
        thu_bars << (types::ToEpochMillis(t) * 1'000'000LL) << ',' << px << ','
                 << (px + 1'000'000'000LL) << ',' << px << ','
                 << (px + 500'000'000LL) << ",100,SPY\n";
    }
    data::DatabentoParseOptions b_opts;
    b_opts.schema = data::DatabentoSchema::kOhlcv1m;
    b_opts.venue = kTestVenue;
    b_opts.symbols = {"SPY"};
    b_opts.rollups = {Timeframe::kM30};
    b_opts.hours = UsHours(false);
    b_opts.now = T("2025-01-10");
    cb.on_bars = [&](const types::Symbol& s, Timeframe tf,
                     std::span<const types::Bar> batch) -> types::Result<void> {
        auto n = bar_store.Save(kTestVenue, s, tf, batch);
        if (!n) {
            return std::unexpected(n.error());
        }
        return {};
    };
    {
        std::istringstream s(thu_bars.str());
        ASSERT_OK(data::ParseDatabentoCsv(s, b_opts, cb));
    }
    const auto targets =
        data::DatabentoLedgerTargets(data::DatabentoSchema::kOhlcv1m,
                                     std::vector<Timeframe>{Timeframe::kM30});
    const std::vector<db::DatabentoImportStore::Interval> thu_slice{
        {T("2025-01-02T14:30:00Z"), T("2025-01-02T21:00:00Z")}};
    ASSERT_OK(
        ledger.Record(kTestVenue, "EQUS.MINI", "SPY", targets, thu_slice));

    // 3. HTTP planner with ledger:
    // - Thursday is recorded in the ledger -> skipped.
    // - Friday has only ONE sparse bar (no bar at close): once imported, the
    //   ledger records Friday as complete, so a second resume skips Friday too
    //   with 0 HTTP calls!
    // - Adding a new `--rollup 15m` later sees `rollup:15m` missing from the
    //   ledger and re-queues both days!
    auto http = std::make_shared<FakeHttp>();
    http->responses.push_back(net::HttpResponse{200, "2.50", {}});  // > 1.00
    http->responses.push_back(net::HttpResponse{200, "0.40", {}});  // <= 1.00
    http->responses.push_back(net::HttpResponse{
        200,
        "ts_event,open,high,low,close,volume,symbol\n"
        "1735914600000000000,592000000000,593000000000,591000000000,"
        "592500000000,200,SPY\n",
        {}});
    data::DatabentoClient::Options c_opts;
    c_opts.sleeper = [](std::chrono::milliseconds) {};
    data::DatabentoClient client("k", http, c_opts);

    data::DatabentoHttpOptions h_opts;
    h_opts.dataset = "EQUS.MINI";
    h_opts.venue = kTestVenue;
    h_opts.schema = data::DatabentoSchema::kOhlcv1m;
    h_opts.symbols = {"SPY"};
    h_opts.rollups = {Timeframe::kM30};
    h_opts.from = T("2025-01-02");
    h_opts.to = T("2025-01-06");
    h_opts.now = T("2025-01-10");
    h_opts.hours = UsHours(false);
    h_opts.max_cost = D("1.00");
    h_opts.sinks.on_bars = cb.on_bars;
    h_opts.load_imported = [&](const types::Symbol& sym,
                               const std::string& target) {
        return ledger.Load(kTestVenue, h_opts.dataset, sym, target, h_opts.from,
                           h_opts.to);
    };
    h_opts.record_imported =
        [&](const types::Symbol& sym, std::span<const std::string> tgs,
            std::span<const data::DatabentoHttpOptions::Interval> slices) {
            return ledger.Record(kTestVenue, h_opts.dataset, sym, tgs, slices);
        };

    auto refused = data::ImportDatabentoHttp(client, h_opts);
    ASSERT_OK(refused);
    EXPECT_TRUE(refused->cost_exceeded);
    EXPECT_EQ(refused->slices_skipped, 1u);
    EXPECT_EQ(refused->slices_planned, 1u);
    ASSERT_EQ(http->requests.size(), 1u);

    auto imported = data::ImportDatabentoHttp(client, h_opts);
    ASSERT_OK(imported);
    EXPECT_FALSE(imported->cost_exceeded);
    EXPECT_EQ(imported->parsed.bars, 1u);

    // Sparse Friday is now recorded in the ledger: re-running makes 0 HTTP
    // calls and plans 0 slices!
    http->requests.clear();
    auto resumed = data::ImportDatabentoHttp(client, h_opts);
    ASSERT_OK(resumed);
    EXPECT_EQ(resumed->slices_skipped, 2u);
    EXPECT_EQ(resumed->slices_planned, 0u);
    EXPECT_TRUE(http->requests.empty());

    // Asking for an additional rollup (`15m`) not yet in the ledger queues
    // both days again (2 session cost queries).
    http->responses.push_back(net::HttpResponse{200, "0.20", {}});
    http->responses.push_back(net::HttpResponse{200, "0.25", {}});
    h_opts.rollups = {Timeframe::kM15, Timeframe::kM30};
    h_opts.dry_run = true;
    auto new_rollup = data::ImportDatabentoHttp(client, h_opts);
    ASSERT_OK(new_rollup);
    EXPECT_EQ(new_rollup->slices_planned, 2u);
    EXPECT_EQ(new_rollup->estimated_cost, D("0.45"));

    // Given the stored 1m bars, the new rollup is made from them instead: no
    // download, no cost, and the ledger then records it.
    h_opts.dry_run = false;
    h_opts.load_stored_bars = [&](const types::Symbol& sym,
                                  types::Timestamp start,
                                  types::Timestamp end) {
        return bar_store.Load(kTestVenue, sym, Timeframe::kM1, start, end);
    };
    http->requests.clear();
    auto rolled = data::ImportDatabentoHttp(client, h_opts);
    ASSERT_OK(rolled);
    EXPECT_EQ(rolled->slices_from_stored, 2u);
    EXPECT_EQ(rolled->slices_planned, 0u);
    EXPECT_EQ(rolled->estimated_cost, D("0"));
    EXPECT_EQ(rolled->parsed.bars, 0u);
    EXPECT_TRUE(http->requests.empty());
    auto m15 = bar_store.Load(kTestVenue, "SPY", Timeframe::kM15,
                              T("2025-01-02"), T("2025-01-03"));
    ASSERT_OK(m15);
    ASSERT_EQ(m15->size(), 26u);  // 09:30 to 16:00 in quarter hours
    EXPECT_EQ(m15->front().open_time, T("2025-01-02T14:30:00Z"));
    EXPECT_EQ(m15->front().open, D("580"));     // the stored 14:30 bar's open
    EXPECT_EQ(m15->front().volume, D("1500"));  // 15 bars of 100
    auto again = data::ImportDatabentoHttp(client, h_opts);
    ASSERT_OK(again);
    EXPECT_EQ(again->slices_skipped, 2u);
    EXPECT_EQ(again->slices_from_stored, 0u);
    h_opts.load_stored_bars = nullptr;
    h_opts.dry_run = true;

    // Near-present `to` (within 24h of `now`) queries
    // `metadata.get_dataset_range` and clamps `to` cleanly (contiguous
    // 14:30..15:30 + 15:30..16:00 coalesce into 1 exact cost query).
    http->requests.clear();
    http->responses.push_back(net::HttpResponse{
        200,
        "{\"end\":\"2025-01-03T16:00:00Z\",\"schema\":{\"tbbo\":{\"end\":"
        "\"2025-01-03T16:00:00Z\"}}}",
        {}});
    http->responses.push_back(net::HttpResponse{200, "0.05", {}});
    data::DatabentoHttpOptions recent_opts;
    recent_opts.venue = kTestVenue;
    recent_opts.schema = data::DatabentoSchema::kTbbo;
    recent_opts.symbols = {"SPY"};
    recent_opts.from = T("2025-01-03T14:30:00Z");
    recent_opts.to = T("2025-01-03T20:00:00Z");
    recent_opts.now = T("2025-01-03T20:05:00Z");  // within 24h!
    recent_opts.hours = UsHours(false);
    recent_opts.dry_run = true;
    auto clamped = data::ImportDatabentoHttp(client, recent_opts);
    ASSERT_OK(clamped);
    ASSERT_TRUE(clamped->clamped_to.has_value());
    EXPECT_EQ(*clamped->clamped_to, T("2025-01-03T16:00:00Z"));
    // 14:30..15:30 and 15:30..16:00 = 2 slices (not 6), 1 exact cost query.
    EXPECT_EQ(clamped->slices_planned, 2u);
    EXPECT_EQ(clamped->estimated_cost, D("0.05"));
    EXPECT_EQ(http->requests.size(), 2u);
    EXPECT_EQ(http->requests[0].method, net::HttpMethod::kGet);

    // If `metadata.get_dataset_range` fails, `ImportDatabentoHttp` logs a
    // warning and falls back to `min(to, now)` rather than aborting.
    http->requests.clear();
    http->responses.push_back(std::unexpected(
        net::ErrorFromHttpStatus({405, "Method Not Allowed", {}})));
    http->responses.push_back(net::HttpResponse{200, "0.12", {}});
    auto fallback = data::ImportDatabentoHttp(client, recent_opts);
    ASSERT_OK(fallback);
    EXPECT_FALSE(fallback->clamped_to.has_value());
    // Unclamped 14:30..20:00 = 6 slices (5h + 30m), 1 contiguous cost query.
    EXPECT_EQ(fallback->slices_planned, 6u);
    EXPECT_EQ(fallback->estimated_cost, D("0.12"));

    // mbp-1, the densest schema, is fetched a quarter of an hour at a time:
    // 14:30..20:00 is 22 slices.
    http->responses.push_back(std::unexpected(
        net::ErrorFromHttpStatus({405, "Method Not Allowed", {}})));
    http->responses.push_back(net::HttpResponse{200, "0.30", {}});
    data::DatabentoHttpOptions mbp_opts = recent_opts;
    mbp_opts.schema = data::DatabentoSchema::kMbp1;
    auto mbp = data::ImportDatabentoHttp(client, mbp_opts);
    ASSERT_OK(mbp);
    EXPECT_EQ(mbp->slices_planned, 22u);

    // 4. End-to-end backtest replay using DatabentoDataSource on `kTestVenue`.
    data::DatabentoDataSource source(
        data::DatabentoDataSource::Options{false, kTestVenue});
    strategy::MaCrossoverParams params;
    params.symbol = "SPY";
    params.timeframe = Timeframe::kM30;
    params.fast_period = 2;
    params.slow_period = 4;
    params.quantity = D("2");
    auto strat = std::make_unique<strategy::MaCrossover>(params);

    backtest::StoredData stored;
    stored.bars = &bar_store;
    stored.quotes = &quote_store;
    auto replay = backtest::LoadReplayData(source, strat->Needs(),
                                           T("2025-01-02T17:00:00Z"),
                                           T("2025-01-02T21:00:00Z"), stored);
    ASSERT_OK(replay);

    backtest::BacktestOptions bt_opts;
    bt_opts.start = T("2025-01-02T17:00:00Z");
    bt_opts.end = T("2025-01-02T21:00:00Z");
    bt_opts.paper.initial_balances = {{"USD", D("10000")}};
    auto result = backtest::RunBacktest(*replay, std::move(strat), bt_opts);
    ASSERT_OK(result);
    EXPECT_GT(result->bars_replayed, 0u);
}

TEST_F(DatabentoDbTest,
       FindsCrossDatasetLedgerConflictsAcrossTargetsAndVenues) {
    db::DatabentoImportStore ledger(mDatabase);
    using Interval = db::DatabentoImportStore::Interval;

    const std::vector<std::string> itch_targets{"ohlcv-1m", "rollup:5m",
                                                "rollup:1h"};
    const std::vector<Interval> mon_slice{
        {T("2025-02-03T14:30:00Z"), T("2025-02-03T21:00:00Z")}};
    ASSERT_OK(
        ledger.Record(kTestVenue, "XNAS.ITCH", "SPY", itch_targets, mon_slice));

    const auto m1_targets =
        data::DatabentoConflictTargets(data::DatabentoSchema::kOhlcv1m, {});
    // Resuming the same dataset, another venue, or another symbol is clean.
    auto same_ds = ledger.FindDatasetConflict(kTestVenue, "XNAS.ITCH", "SPY",
                                              m1_targets, mon_slice);
    ASSERT_OK(same_ds);
    EXPECT_FALSE(same_ds->has_value());

    auto other_venue = ledger.FindDatasetConflict(
        kAltVenue, "EQUS.MINI", "SPY", m1_targets, mon_slice);
    ASSERT_OK(other_venue);
    EXPECT_FALSE(other_venue->has_value());

    auto other_sym = ledger.FindDatasetConflict(kTestVenue, "EQUS.MINI", "QQQ",
                                                m1_targets, mon_slice);
    ASSERT_OK(other_sym);
    EXPECT_FALSE(other_sym->has_value());

    // Half-open neighbors and disjoint spans around [14:30Z, 21:00Z) do not
    // collide.
    const std::vector<Interval> around{
        {T("2025-02-03T12:00:00Z"), T("2025-02-03T14:30:00Z")},
        {T("2025-02-03T21:00:00Z"), T("2025-02-04T01:00:00Z")}};
    auto disjoint = ledger.FindDatasetConflict(kTestVenue, "EQUS.MINI", "SPY",
                                               m1_targets, around);
    ASSERT_OK(disjoint);
    EXPECT_FALSE(disjoint->has_value());

    // Unrelated destinations (`trades`, `ohlcv-1d`, quotes) do not collide
    // with intraday bar targets.
    for (const auto schema :
         {data::DatabentoSchema::kOhlcv1d, data::DatabentoSchema::kBbo1s,
          data::DatabentoSchema::kTrades}) {
        auto ok = ledger.FindDatasetConflict(
            kTestVenue, "EQUS.MINI", "SPY",
            data::DatabentoConflictTargets(schema, {}), mon_slice);
        ASSERT_OK(ok);
        EXPECT_FALSE(ok->has_value());
    }

    // Overlapping same-target import (`ohlcv-1m`) conflicts.
    const std::vector<Interval> overlap{
        {T("2025-02-03T15:00:00Z"), T("2025-02-03T16:00:00Z")}};
    auto m1_conflict = ledger.FindDatasetConflict(
        kTestVenue, "EQUS.MINI", "SPY", m1_targets, overlap);
    ASSERT_OK(m1_conflict);
    ASSERT_TRUE(m1_conflict->has_value());
    EXPECT_EQ((*m1_conflict)->dataset, "XNAS.ITCH");
    EXPECT_EQ((*m1_conflict)->target, "ohlcv-1m");
    EXPECT_EQ((*m1_conflict)->slice.first, T("2025-02-03T14:30:00Z"));
    EXPECT_EQ((*m1_conflict)->slice.second, T("2025-02-03T21:00:00Z"));

    // Native-vs-rollup cross-dataset conflicts: `ohlcv-5m` vs recorded
    // `rollup:5m`, and `ohlcv-1h` vs recorded `rollup:1h`.
    const std::vector<std::string> native_5m{"ohlcv-5m", "rollup:5m"};
    auto m5_conflict = ledger.FindDatasetConflict(
        kTestVenue, "EQUS.MINI", "SPY", native_5m, overlap);
    ASSERT_OK(m5_conflict);
    ASSERT_TRUE(m5_conflict->has_value());
    EXPECT_EQ((*m5_conflict)->dataset, "XNAS.ITCH");
    EXPECT_EQ((*m5_conflict)->target, "rollup:5m");

    auto h1_conflict = ledger.FindDatasetConflict(
        kTestVenue, "EQUS.MINI", "SPY",
        data::DatabentoConflictTargets(data::DatabentoSchema::kOhlcv1h, {}),
        overlap);
    ASSERT_OK(h1_conflict);
    ASSERT_TRUE(h1_conflict->has_value());
    EXPECT_EQ((*h1_conflict)->dataset, "XNAS.ITCH");
    EXPECT_EQ((*h1_conflict)->target, "rollup:1h");

    // Quote schemas share `quotes`: `bbo-1s` conflicts with recorded `tbbo`.
    const std::vector<std::string> tbbo_target{"tbbo"};
    ASSERT_OK(
        ledger.Record(kTestVenue, "XNAS.ITCH", "SPY", tbbo_target, overlap));
    auto quote_conflict = ledger.FindDatasetConflict(
        kTestVenue, "EQUS.MINI", "SPY",
        data::DatabentoConflictTargets(data::DatabentoSchema::kBbo1s, {}),
        mon_slice);
    ASSERT_OK(quote_conflict);
    ASSERT_TRUE(quote_conflict->has_value());
    EXPECT_EQ((*quote_conflict)->dataset, "XNAS.ITCH");
    EXPECT_EQ((*quote_conflict)->target, "tbbo");

    // Trimming an interior `[15:00Z, 16:00Z)` window splits `XNAS.ITCH`'s
    // Monday `[14:30Z, 21:00Z)` `ohlcv-1m` interval into `[14:30Z, 15:00Z)`
    // and `[16:00Z, 21:00Z)`, clearing the conflict on `[15:00Z, 16:00Z)`
    // while keeping conflicts on the untouched prefix and suffix.
    const std::vector<Interval> fri_slice{
        {T("2025-01-31T14:30:00Z"), T("2025-01-31T21:00:00Z")}};
    ASSERT_OK(
        ledger.Record(kTestVenue, "XNAS.ITCH", "SPY", m1_targets, fri_slice));
    ASSERT_OK(ledger.TrimOtherDatasets(kTestVenue, "EQUS.MINI", "SPY",
                                       m1_targets, overlap));

    auto trimmed_mid = ledger.FindDatasetConflict(kTestVenue, "EQUS.MINI",
                                                  "SPY", m1_targets, overlap);
    ASSERT_OK(trimmed_mid);
    EXPECT_FALSE(trimmed_mid->has_value());

    const std::vector<Interval> left_check{
        {T("2025-02-03T14:30:00Z"), T("2025-02-03T15:00:00Z")}};
    const std::vector<Interval> right_check{
        {T("2025-02-03T16:00:00Z"), T("2025-02-03T17:00:00Z")}};
    auto left_hit = ledger.FindDatasetConflict(kTestVenue, "EQUS.MINI", "SPY",
                                               m1_targets, left_check);
    auto right_hit = ledger.FindDatasetConflict(kTestVenue, "EQUS.MINI", "SPY",
                                                m1_targets, right_check);
    ASSERT_OK(left_hit);
    ASSERT_OK(right_hit);
    ASSERT_TRUE(left_hit->has_value());
    ASSERT_TRUE(right_hit->has_value());
    EXPECT_EQ((*left_hit)->slice,
              (Interval{T("2025-02-03T14:30:00Z"), T("2025-02-03T15:00:00Z")}));
    EXPECT_EQ((*right_hit)->slice,
              (Interval{T("2025-02-03T16:00:00Z"), T("2025-02-03T21:00:00Z")}));

    // Trimming the full Monday session removes both halves while preserving
    // Friday's untouched `XNAS.ITCH` interval.
    ASSERT_OK(ledger.TrimOtherDatasets(kTestVenue, "EQUS.MINI", "SPY",
                                       m1_targets, mon_slice));
    auto mon_clear = ledger.FindDatasetConflict(kTestVenue, "EQUS.MINI", "SPY",
                                                m1_targets, mon_slice);
    ASSERT_OK(mon_clear);
    EXPECT_FALSE(mon_clear->has_value());
    auto fri_kept = ledger.Load(kTestVenue, "XNAS.ITCH", "SPY", "ohlcv-1m",
                                T("2025-01-31"), T("2025-02-01"));
    ASSERT_OK(fri_kept);
    ASSERT_EQ(fri_kept->size(), 1u);
    EXPECT_EQ(fri_kept->front(), fri_slice.front());
}

TEST_F(DatabentoDbTest,
       CliHonorsConfiguredVenueAndRefusesCrossDatasetOverwrites) {
    std::error_code ec;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    ASSERT_FALSE(ec);
    const auto app = self.parent_path() / "kestrel_app";
    if (!std::filesystem::exists(app)) {
        GTEST_SKIP() << "kestrel_app not built alongside kestrel_tests";
    }
    const auto db_opts = kestrel::testing::TestConnectionOptions();
    ASSERT_OK(db_opts);

    struct TempDir {
        std::filesystem::path path;
        explicit TempDir(std::filesystem::path p) : path(std::move(p)) {
            std::filesystem::remove_all(path);
            std::filesystem::create_directories(path);
        }
        ~TempDir() {
            std::error_code err;
            std::filesystem::remove_all(path, err);
        }
    } dir(std::filesystem::temp_directory_path() / (kTestVenue + "-cli"));

    const auto secrets_path = dir.path / "secrets.toml";
    {
        std::ofstream out(secrets_path);
        out << "[databento]\napi_key = \"db-test-key\"\n";
        if (!db_opts->password.empty()) {
            out << "[database]\npassword = \"" << db_opts->password << "\"\n";
        }
    }
    std::filesystem::permissions(secrets_path,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write);

    CannedLoopbackHttp server;
    const auto write_cfg = [&](const std::filesystem::path& path,
                               std::string_view dataset,
                               std::string_view venue) {
        std::ofstream out(path);
        out << "[general]\n"
            << "provider = \"databento\"\n"
            << "mode = \"paper\"\n"
            << "symbols = [\"SPY\"]\n\n"
            << "[paper]\n"
            << "initial_balances = { USD = \"10000\" }\n\n"
            << "[databento]\n"
            << "dataset = \"" << dataset << "\"\n"
            << "venue = \"" << venue << "\"\n"
            << "rest_url = \"" << server.BaseUrl() << "\"\n\n"
            << "[strategy]\n"
            << "symbol = \"SPY\"\n"
            << "quantity = \"1\"\n"
            << "timeframe = \"5m\"\n"
            << "fast_period = 1\n"
            << "slow_period = 2\n\n"
            << "[database]\n"
            << "dbname = \"" << db_opts->dbname << "\"\n";
        if (!db_opts->host.empty()) {
            out << "host = \"" << db_opts->host << "\"\n";
        }
        if (db_opts->port) {
            out << "port = " << *db_opts->port << "\n";
        }
        if (!db_opts->user.empty()) {
            out << "user = \"" << db_opts->user << "\"\n";
        }
    };

    const auto itch_cfg = dir.path / "itch.toml";
    const auto equs_alt_cfg = dir.path / "equs_alt.toml";
    write_cfg(itch_cfg, "XNAS.ITCH", kTestVenue);
    write_cfg(equs_alt_cfg, "EQUS.MINI", kAltVenue);

    const auto make_1m_csv = [](types::Timestamp open, int count,
                                std::int64_t base_px_whole) {
        std::ostringstream csv;
        csv << "ts_event,open,high,low,close,volume,symbol\n";
        for (int m = 0; m < count; ++m) {
            const auto t = open + std::chrono::minutes(m);
            const std::int64_t px = (base_px_whole + m) * 1'000'000'000LL;
            csv << (types::ToEpochMillis(t) * 1'000'000LL) << ',' << px << ','
                << (px + 500'000'000LL) << ',' << px << ','
                << (px + 250'000'000LL) << ",100,SPY\n";
        }
        return csv.str();
    };

    // 1. Import XNAS.ITCH on Monday 2025-02-03 under `kTestVenue` (`ohlcv-1m`
    // + `rollup:5m`).
    server.Enqueue("0.04");
    server.Enqueue(make_1m_csv(T("2025-02-03T14:30:00Z"), 30, 500));
    const std::vector<std::string> import_itch{
        "--config", itch_cfg.string(),
        "databento", "--schema", "ohlcv-1m",
        "--rollup", "5m",
        "--from", "2025-02-03",
        "--to", "2025-02-04",
        "--max-cost", "1.00",
        "--store"};
    auto r_itch = RunKestrelApp(app, import_itch);
    ASSERT_EQ(r_itch.exit_code, 0) << r_itch.output;
    EXPECT_EQ(server.Seen(), 2u);

    // 2. Overlapping EQUS.MINI import under the same `kTestVenue` is refused
    // with exit code 2 (both `--store` and `--dry-run`) before hitting HTTP,
    // naming both datasets and `[databento] venue`.
    server.ResetSeen();
    const std::vector<std::string> conflict_store{
        "--config", itch_cfg.string(),
        "databento", "--schema", "ohlcv-1m",
        "--dataset", "EQUS.MINI",
        "--from", "2025-02-03",
        "--to", "2025-02-04",
        "--max-cost", "1.00",
        "--store"};
    auto r_conflict = RunKestrelApp(app, conflict_store);
    EXPECT_EQ(r_conflict.exit_code, 2) << r_conflict.output;
    EXPECT_EQ(server.Seen(), 0u);
    EXPECT_NE(r_conflict.output.find("XNAS.ITCH"), std::string::npos)
        << r_conflict.output;
    EXPECT_NE(r_conflict.output.find("EQUS.MINI"), std::string::npos)
        << r_conflict.output;
    EXPECT_NE(r_conflict.output.find("[databento] venue"), std::string::npos)
        << r_conflict.output;
    EXPECT_NE(r_conflict.output.find("--force"), std::string::npos)
        << r_conflict.output;

    const std::vector<std::string> conflict_dry{
        "--config", itch_cfg.string(),
        "databento", "--schema", "ohlcv-1m",
        "--dataset", "EQUS.MINI",
        "--from", "2025-02-03",
        "--to", "2025-02-04",
        "--dry-run"};
    auto r_dry = RunKestrelApp(app, conflict_dry);
    EXPECT_EQ(r_dry.exit_code, 2) << r_dry.output;
    EXPECT_EQ(server.Seen(), 0u);
    EXPECT_NE(r_dry.output.find("XNAS.ITCH"), std::string::npos);
    EXPECT_NE(r_dry.output.find("EQUS.MINI"), std::string::npos);

    // 3. Resuming the same dataset (`XNAS.ITCH`) without `--force` succeeds
    // and skips the recorded session with 0 HTTP calls.
    auto r_resume = RunKestrelApp(app, import_itch);
    EXPECT_EQ(r_resume.exit_code, 0) << r_resume.output;
    EXPECT_EQ(server.Seen(), 0u);

    // 4. Importing EQUS.MINI on Monday under a distinct `[databento] venue`
    // (`kAltVenue`) succeeds, as do `--file` quote and trade imports, and
    // `backtest` reads from `kAltVenue`.
    server.Enqueue("0.04");
    server.Enqueue(make_1m_csv(T("2025-02-03T14:30:00Z"), 30, 600));
    const std::vector<std::string> import_equs_alt{
        "--config", equs_alt_cfg.string(),
        "databento", "--schema", "ohlcv-1m",
        "--rollup", "5m",
        "--from", "2025-02-03",
        "--to", "2025-02-04",
        "--max-cost", "1.00",
        "--store"};
    auto r_alt = RunKestrelApp(app, import_equs_alt);
    ASSERT_EQ(r_alt.exit_code, 0) << r_alt.output;

    const auto quotes_csv = dir.path / "quotes.csv";
    {
        std::ofstream(quotes_csv)
            << "ts_recv,bid_px_00,ask_px_00,bid_sz_00,ask_sz_00,symbol\n"
            << "2025-02-03T14:30:01.000000000Z,600.00,600.02,100,100,SPY\n";
    }
    const auto trades_csv = dir.path / "trades.csv";
    {
        std::ofstream(trades_csv)
            << "ts_recv,ts_event,action,price,size,side,symbol\n"
            << "2025-02-03T14:30:02.000000000Z,2025-02-03T14:30:02.000000000Z,"
               "T,600.01,50,B,SPY\n";
    }
    auto r_quotes = RunKestrelApp(
        app, std::vector<std::string>{"--config", equs_alt_cfg.string(),
                                      "databento", "--schema", "bbo-1s",
                                      "--file", quotes_csv.string(),
                                      "--store"});
    ASSERT_EQ(r_quotes.exit_code, 0) << r_quotes.output;
    auto r_trades = RunKestrelApp(
        app, std::vector<std::string>{"--config", equs_alt_cfg.string(),
                                      "databento", "--schema", "trades",
                                      "--file", trades_csv.string(),
                                      "--store"});
    ASSERT_EQ(r_trades.exit_code, 0) << r_trades.output;

    db::BarStore bar_store(mDatabase);
    db::QuoteStore quote_store(mDatabase);
    db::MarketTradeStore trade_store(mDatabase);
    db::DatabentoImportStore ledger(mDatabase);

    auto itch_bars = bar_store.Load(kTestVenue, "SPY", Timeframe::kM5,
                                    T("2025-02-03"), T("2025-02-04"));
    auto equs_bars = bar_store.Load(kAltVenue, "SPY", Timeframe::kM5,
                                    T("2025-02-03"), T("2025-02-04"));
    ASSERT_OK(itch_bars);
    ASSERT_OK(equs_bars);
    ASSERT_EQ(itch_bars->size(), 6u);
    ASSERT_EQ(equs_bars->size(), 6u);
    EXPECT_EQ(itch_bars->front().open, D("500"));
    EXPECT_EQ(equs_bars->front().open, D("600"));

    auto alt_quotes =
        quote_store.Load(kAltVenue, "SPY", T("2025-02-03"), T("2025-02-04"));
    auto main_quotes =
        quote_store.Load(kTestVenue, "SPY", T("2025-02-03"), T("2025-02-04"));
    ASSERT_OK(alt_quotes);
    ASSERT_OK(main_quotes);
    ASSERT_EQ(alt_quotes->size(), 1u);
    EXPECT_EQ(alt_quotes->front().venue, kAltVenue);
    EXPECT_TRUE(main_quotes->empty());

    auto alt_trades =
        trade_store.Load(kAltVenue, "SPY", T("2025-02-03"), T("2025-02-04"));
    ASSERT_OK(alt_trades);
    EXPECT_EQ(alt_trades->size(), 1u);

    auto alt_ledger = ledger.Load(kAltVenue, "EQUS.MINI", "SPY", "ohlcv-1m",
                                  T("2025-02-03"), T("2025-02-04"));
    ASSERT_OK(alt_ledger);
    EXPECT_EQ(alt_ledger->size(), 1u);

    auto r_bt = RunKestrelApp(
        app, std::vector<std::string>{
                 "--config", equs_alt_cfg.string(), "backtest", "ma_crossover",
                 "--from", "2025-02-03T14:45:00Z", "--to",
                 "2025-02-03T15:00:00Z"});
    ASSERT_EQ(r_bt.exit_code, 0) << r_bt.output;
    EXPECT_NE(r_bt.output.find("bars replayed: 3"), std::string::npos)
        << r_bt.output;

    // 5. Non-overlapping Tuesday 2025-02-04 import of EQUS.MINI under
    // `kTestVenue` succeeds without `--force`.
    server.Enqueue("0.04");
    server.Enqueue(make_1m_csv(T("2025-02-04T14:30:00Z"), 5, 550));
    auto r_non_overlap = RunKestrelApp(
        app, std::vector<std::string>{
                 "--config", itch_cfg.string(), "databento", "--schema",
                 "ohlcv-1m", "--dataset", "EQUS.MINI", "--from", "2025-02-04",
                 "--to", "2025-02-05", "--max-cost", "1.00", "--store"});
    ASSERT_EQ(r_non_overlap.exit_code, 0) << r_non_overlap.output;

    // 6. Overlapping Monday 2025-02-03 `--force` import of EQUS.MINI under
    // `kTestVenue` replaces XNAS.ITCH's rows (removing minutes where EQUS.MINI
    // has no bar!) and trims XNAS.ITCH's Monday ledger rows so subsequent
    // non-`--force` `--dry-run`, resume, and `$0` `--rollup` runs on EQUS.MINI
    // succeed cleanly.
    server.ResetSeen();
    server.Enqueue("0.04");
    // Only 20 1m bars (14:30..14:49 = four 5m bars), omitting XNAS.ITCH's
    // 14:50..14:59 bars!
    server.Enqueue(make_1m_csv(T("2025-02-03T14:30:00Z"), 20, 610));
    auto r_forced = RunKestrelApp(
        app,
        std::vector<std::string>{
            "--config", itch_cfg.string(), "databento", "--schema", "ohlcv-1m",
            "--rollup", "5m", "--dataset", "EQUS.MINI", "--from", "2025-02-03",
            "--to", "2025-02-04", "--max-cost", "1.00", "--store", "--force"});
    ASSERT_EQ(r_forced.exit_code, 0) << r_forced.output;

    auto overwritten_1m = bar_store.Load(kTestVenue, "SPY", Timeframe::kM1,
                                         T("2025-02-03"), T("2025-02-04"));
    auto overwritten_5m = bar_store.Load(kTestVenue, "SPY", Timeframe::kM5,
                                         T("2025-02-03"), T("2025-02-04"));
    ASSERT_OK(overwritten_1m);
    ASSERT_OK(overwritten_5m);
    ASSERT_EQ(overwritten_1m->size(), 20u);
    ASSERT_EQ(overwritten_5m->size(), 4u);
    EXPECT_EQ(overwritten_5m->front().open, D("610"));

    // Subsequent non-`--force` `--dry-run` and `$0` stored-1m rollup (`10m`)
    // on EQUS.MINI succeed with 0 HTTP calls and no stale XNAS.ITCH conflict.
    server.ResetSeen();
    auto r_after_dry = RunKestrelApp(
        app,
        std::vector<std::string>{
            "--config", itch_cfg.string(), "databento", "--schema", "ohlcv-1m",
            "--rollup", "5m", "--dataset", "EQUS.MINI", "--from", "2025-02-03",
            "--to", "2025-02-04", "--dry-run"});
    ASSERT_EQ(r_after_dry.exit_code, 0) << r_after_dry.output;
    EXPECT_EQ(server.Seen(), 0u);

    auto r_free_rollup = RunKestrelApp(
        app, std::vector<std::string>{
                 "--config", itch_cfg.string(), "databento", "--schema",
                 "ohlcv-1m", "--rollup", "5m,10m", "--dataset", "EQUS.MINI",
                 "--from", "2025-02-03", "--to", "2025-02-04", "--max-cost",
                 "1.00", "--store"});
    ASSERT_EQ(r_free_rollup.exit_code, 0) << r_free_rollup.output;
    EXPECT_EQ(server.Seen(), 0u);
    auto rolled_10m = bar_store.Load(kTestVenue, "SPY", Timeframe::kM10,
                                     T("2025-02-03"), T("2025-02-04"));
    ASSERT_OK(rolled_10m);
    ASSERT_EQ(rolled_10m->size(), 2u);
    EXPECT_EQ(rolled_10m->front().open, D("610"));

    // 7. Quotes and trades `--force` replacement: import XNAS.ITCH quotes &
    // trades with two rows each, verify EQUS.MINI is refused without `--force`,
    // then `--force` replace with a single EQUS.MINI row at a distinct
    // timestamp and confirm XNAS.ITCH's rows are gone (not interleaved) and
    // non-`--force` EQUS.MINI `--dry-run` succeeds.
    server.Enqueue("0.02");
    server.Enqueue(
        "ts_recv,bid_px_00,ask_px_00,bid_sz_00,ask_sz_00,symbol\n"
        "1738593001000000000,500000000000,500020000000,100,100,SPY\n"
        "1738593301000000000,501000000000,501020000000,100,100,SPY\n");
    ASSERT_EQ(RunKestrelApp(app, std::vector<std::string>{
                                     "--config", itch_cfg.string(),
                                     "databento", "--schema", "bbo-1s",
                                     "--from", "2025-02-03", "--to",
                                     "2025-02-04", "--max-cost", "1.00",
                                     "--store"})
                  .exit_code,
              0);
    EXPECT_EQ(RunKestrelApp(app, std::vector<std::string>{
                                     "--config", itch_cfg.string(),
                                     "databento", "--schema", "bbo-1s",
                                     "--dataset", "EQUS.MINI", "--from",
                                     "2025-02-03", "--to", "2025-02-04",
                                     "--dry-run"})
                  .exit_code,
              2);
    server.Enqueue("0.02");
    server.Enqueue(
        "ts_recv,bid_px_00,ask_px_00,bid_sz_00,ask_sz_00,symbol\n"
        "1738593005000000000,610000000000,610020000000,200,200,SPY\n");
    auto r_forced_q = RunKestrelApp(
        app, std::vector<std::string>{
                 "--config", itch_cfg.string(), "databento", "--schema",
                 "bbo-1s", "--dataset", "EQUS.MINI", "--from", "2025-02-03",
                 "--to", "2025-02-04", "--max-cost", "1.00", "--store",
                 "--force"});
    ASSERT_EQ(r_forced_q.exit_code, 0) << r_forced_q.output;
    auto replaced_q =
        quote_store.Load(kTestVenue, "SPY", T("2025-02-03"), T("2025-02-04"));
    ASSERT_OK(replaced_q);
    ASSERT_EQ(replaced_q->size(), 1u);
    EXPECT_EQ(replaced_q->front().bid, D("610"));
    server.ResetSeen();
    EXPECT_EQ(RunKestrelApp(app, std::vector<std::string>{
                                     "--config", itch_cfg.string(),
                                     "databento", "--schema", "bbo-1s",
                                     "--dataset", "EQUS.MINI", "--from",
                                     "2025-02-03", "--to", "2025-02-04",
                                     "--dry-run"})
                  .exit_code,
              0);
    EXPECT_EQ(server.Seen(), 0u);

    server.Enqueue("0.02");
    server.Enqueue(
        "ts_recv,ts_event,action,price,size,side,symbol\n"
        "1738593002000000000,1738593002000000000,T,500010000000,50,B,SPY\n"
        "1738593302000000000,1738593302000000000,T,501010000000,50,B,SPY\n");
    ASSERT_EQ(RunKestrelApp(app, std::vector<std::string>{
                                     "--config", itch_cfg.string(),
                                     "databento", "--schema", "trades",
                                     "--from", "2025-02-03T14:30:00Z", "--to",
                                     "2025-02-03T15:30:00Z", "--max-cost",
                                     "1.00", "--store"})
                  .exit_code,
              0);
    EXPECT_EQ(RunKestrelApp(app, std::vector<std::string>{
                                     "--config", itch_cfg.string(),
                                     "databento", "--schema", "trades",
                                     "--dataset", "EQUS.MINI", "--from",
                                     "2025-02-03T14:30:00Z", "--to",
                                     "2025-02-03T15:30:00Z", "--dry-run"})
                  .exit_code,
              2);
    server.Enqueue("0.02");
    server.Enqueue(
        "ts_recv,ts_event,action,price,size,side,symbol\n"
        "1738593006000000000,1738593006000000000,T,610050000000,75,A,SPY\n");
    auto r_forced_t = RunKestrelApp(
        app, std::vector<std::string>{
                 "--config", itch_cfg.string(), "databento", "--schema",
                 "trades", "--dataset", "EQUS.MINI", "--from",
                 "2025-02-03T14:30:00Z", "--to", "2025-02-03T15:30:00Z",
                 "--max-cost", "1.00", "--store", "--force"});
    ASSERT_EQ(r_forced_t.exit_code, 0) << r_forced_t.output;
    auto replaced_t =
        trade_store.Load(kTestVenue, "SPY", T("2025-02-03"), T("2025-02-04"));
    ASSERT_OK(replaced_t);
    ASSERT_EQ(replaced_t->size(), 1u);
    EXPECT_EQ(replaced_t->front().price, D("610.05"));
    server.ResetSeen();
    EXPECT_EQ(RunKestrelApp(app, std::vector<std::string>{
                                     "--config", itch_cfg.string(),
                                     "databento", "--schema", "trades",
                                     "--dataset", "EQUS.MINI", "--from",
                                     "2025-02-03T14:30:00Z", "--to",
                                     "2025-02-03T15:30:00Z", "--dry-run"})
                  .exit_code,
              0);
    EXPECT_EQ(server.Seen(), 0u);

    // 8. Mid-bar `--force` on `ohlcv-1h`: with `14:00Z..20:00Z` stored from
    // `XNAS.ITCH` (under `kAltVenue`, where no 09:30 `rollup:1h` exists),
    // running `--force --to 2025-02-03T16:30:00Z` for `EQUS.MINI` replaces
    // `14:00Z` and `15:00Z` while preserving the existing `16:00Z..20:00Z`
    // bars (even when the server sends a forming `16:00Z` row) and keeping
    // `XNAS.ITCH`'s `[16:00Z, 21:00Z)` ledger ownership intact.
    const auto make_1h_csv = [](types::Timestamp open, int count,
                                std::int64_t base_px_whole) {
        std::ostringstream csv;
        csv << "ts_event,open,high,low,close,volume,symbol\n";
        for (int h = 0; h < count; ++h) {
            const auto t = open + std::chrono::hours(h);
            const std::int64_t px = (base_px_whole + h) * 1'000'000'000LL;
            csv << (types::ToEpochMillis(t) * 1'000'000LL) << ',' << px << ','
                << (px + 500'000'000LL) << ',' << px << ','
                << (px + 250'000'000LL) << ",1000,SPY\n";
        }
        return csv.str();
    };
    server.Enqueue("0.03");
    server.Enqueue(make_1h_csv(T("2025-02-03T14:00:00Z"), 7, 500));
    auto r_h1_seed = RunKestrelApp(
        app, std::vector<std::string>{
                 "--config", equs_alt_cfg.string(), "databento", "--schema",
                 "ohlcv-1h", "--dataset", "XNAS.ITCH", "--from", "2025-02-03",
                 "--to", "2025-02-04", "--max-cost", "1.00", "--store"});
    ASSERT_EQ(r_h1_seed.exit_code, 0) << r_h1_seed.output;

    server.Enqueue("0.02");
    server.Enqueue(make_1h_csv(T("2025-02-03T14:00:00Z"), 3, 700));
    auto r_h1_mid_force = RunKestrelApp(
        app,
        std::vector<std::string>{
            "--config", equs_alt_cfg.string(), "databento", "--schema",
            "ohlcv-1h", "--dataset", "EQUS.MINI", "--from", "2025-02-03",
            "--to", "2025-02-03T16:30:00Z", "--max-cost", "1.00", "--store",
            "--force"});
    ASSERT_EQ(r_h1_mid_force.exit_code, 0) << r_h1_mid_force.output;

    auto h1_bars = bar_store.Load(kAltVenue, "SPY", Timeframe::kH1,
                                  T("2025-02-03"), T("2025-02-04"));
    ASSERT_OK(h1_bars);
    ASSERT_EQ(h1_bars->size(), 7u);
    EXPECT_EQ((*h1_bars)[0].open_time, T("2025-02-03T14:00:00Z"));
    EXPECT_EQ((*h1_bars)[0].open, D("700"));
    EXPECT_EQ((*h1_bars)[1].open_time, T("2025-02-03T15:00:00Z"));
    EXPECT_EQ((*h1_bars)[1].open, D("701"));
    EXPECT_EQ((*h1_bars)[2].open_time, T("2025-02-03T16:00:00Z"));
    EXPECT_EQ((*h1_bars)[2].open, D("502"));
    EXPECT_EQ((*h1_bars)[6].open_time, T("2025-02-03T20:00:00Z"));
    EXPECT_EQ((*h1_bars)[6].open, D("506"));

    server.ResetSeen();
    auto r_h1_done = RunKestrelApp(
        app, std::vector<std::string>{
                 "--config", equs_alt_cfg.string(), "databento", "--schema",
                 "ohlcv-1h", "--dataset", "EQUS.MINI", "--from", "2025-02-03",
                 "--to", "2025-02-03T16:30:00Z", "--dry-run"});
    EXPECT_EQ(r_h1_done.exit_code, 0) << r_h1_done.output;
    EXPECT_EQ(server.Seen(), 0u);

    auto r_h1_tail_conflict = RunKestrelApp(
        app, std::vector<std::string>{
                 "--config", equs_alt_cfg.string(), "databento", "--schema",
                 "ohlcv-1h", "--dataset", "EQUS.MINI", "--from",
                 "2025-02-03T16:00:00Z", "--to", "2025-02-03T21:00:00Z",
                 "--dry-run"});
    EXPECT_EQ(r_h1_tail_conflict.exit_code, 2) << r_h1_tail_conflict.output;
    EXPECT_NE(r_h1_tail_conflict.output.find("XNAS.ITCH"), std::string::npos);
}

TEST_F(DatabentoDbTest,
       TransactionRefusesMidTransactionReconnectAndAbortedCommit) {
    const auto db_opts = kestrel::testing::TestConnectionOptions();
    ASSERT_OK(db_opts);
    auto raw = db::Database::Connect(*db_opts);
    ASSERT_OK(raw);
    std::shared_ptr<db::Database> conn(std::move(*raw));

    db::BarStore tx_bars(conn);
    db::DatabentoImportStore tx_ledger(conn);
    db::BarStore obs_bars(mDatabase);
    db::DatabentoImportStore obs_ledger(mDatabase);

    using Interval = db::DatabentoImportStore::Interval;
    const std::vector<Interval> slice{
        {T("2025-02-03T14:30:00Z"), T("2025-02-03T15:00:00Z")}};
    const std::vector<std::string> targets{"ohlcv-1m"};
    const auto make_bar = [](const char* price) {
        types::Bar b;
        b.open_time = T("2025-02-03T14:30:00Z");
        b.open = b.high = b.low = b.close = D(price);
        b.volume = D("100");
        return b;
    };

    ASSERT_OK(obs_bars.Save(kTestVenue, "SPY", Timeframe::kM1,
                            std::vector<types::Bar>{make_bar("500")}));
    ASSERT_OK(
        obs_ledger.Record(kTestVenue, "XNAS.ITCH", "SPY", targets, slice));

    // 1. Swallowed connection loss mid-transaction (as when a non-fatal helper
    // inside `BarStore::Save` logs and ignores a dropped connection): later
    // statements inside the transaction must NOT auto-reconnect into
    // autocommit mode, `Commit` must fail, and both old bars and old ledger
    // rows must remain intact.
    {
        kestrel::testing::ErrorLines warnings(spdlog::level::warn);
        auto tx = conn->BeginTransaction();
        ASSERT_OK(tx);
        ASSERT_OK(
            tx_ledger.ClearBars(kTestVenue, "SPY", Timeframe::kM1, slice));
        ASSERT_OK(tx_bars.Save(kTestVenue, "SPY", Timeframe::kM1,
                               std::vector<types::Bar>{make_bar("600")}));
        EXPECT_FALSE(
            conn->Query("SELECT pg_terminate_backend(pg_backend_pid())"));

        auto after_drop =
            tx_ledger.Record(kTestVenue, "EQUS.MINI", "SPY", targets, slice);
        ASSERT_FALSE(after_drop);
        EXPECT_EQ(after_drop.error().category, types::ErrorCategory::kNetwork);
        EXPECT_NE(
            after_drop.error().message.find("connection lost during a "
                                            "transaction"),
            std::string::npos)
            << after_drop.error().message;
        EXPECT_EQ(warnings.Count("connection lost, reconnecting"), 0u);

        auto committed = tx->Commit();
        ASSERT_FALSE(committed);
        EXPECT_EQ(committed.error().category, types::ErrorCategory::kNetwork);
    }

    auto check_intact = [&] {
        auto bars = obs_bars.Load(kTestVenue, "SPY", Timeframe::kM1,
                                  T("2025-02-03"), T("2025-02-04"));
        ASSERT_OK(bars);
        ASSERT_EQ(bars->size(), 1u);
        EXPECT_EQ(bars->front().open, D("500"));

        auto itch = obs_ledger.Load(kTestVenue, "XNAS.ITCH", "SPY", "ohlcv-1m",
                                    T("2025-02-03"), T("2025-02-04"));
        auto equs = obs_ledger.Load(kTestVenue, "EQUS.MINI", "SPY", "ohlcv-1m",
                                    T("2025-02-03"), T("2025-02-04"));
        ASSERT_OK(itch);
        ASSERT_OK(equs);
        EXPECT_EQ(itch->size(), 1u);
        EXPECT_TRUE(equs->empty());
    };
    check_intact();

    // Once the failed Transaction scope has ended, the next call reconnects.
    ASSERT_OK(conn->Query("SELECT 1"));

    // 2. Direct `Commit` immediately after a swallowed disconnect (with no
    // intervening `Query`) also fails without reconnecting.
    {
        auto tx = conn->BeginTransaction();
        ASSERT_OK(tx);
        ASSERT_OK(
            tx_ledger.ClearBars(kTestVenue, "SPY", Timeframe::kM1, slice));
        EXPECT_FALSE(
            conn->Query("SELECT pg_terminate_backend(pg_backend_pid())"));

        auto committed = tx->Commit();
        ASSERT_FALSE(committed);
        EXPECT_EQ(committed.error().category, types::ErrorCategory::kNetwork);
    }
    check_intact();
    ASSERT_OK(conn->Query("SELECT 1"));

    // 3. A swallowed SQL error leaves the session in `PQTRANS_INERROR`;
    // `Commit` must fail and roll back rather than letting PostgreSQL turn
    // `COMMIT` into a `PGRES_COMMAND_OK` `ROLLBACK`.
    {
        auto tx = conn->BeginTransaction();
        ASSERT_OK(tx);
        ASSERT_OK(
            tx_ledger.ClearBars(kTestVenue, "SPY", Timeframe::kM1, slice));
        EXPECT_FALSE(conn->Query("SELECT 1 / 0"));

        auto committed = tx->Commit();
        ASSERT_FALSE(committed);
        EXPECT_EQ(committed.error().category, types::ErrorCategory::kInternal);
    }
    check_intact();
    ASSERT_OK(conn->Query("SELECT 1"));
}

}  // namespace
