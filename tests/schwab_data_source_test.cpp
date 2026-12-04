#include "kestrel/data/schwab_data_source.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "error_lines.hpp"
#include "kestrel/data/recent_bars.hpp"
#include "kestrel/types/market_hours.hpp"
#include "test_helpers.hpp"

namespace kestrel::data {
namespace {

using namespace std::chrono_literals;
using types::Timeframe;

types::Timestamp At(const char* iso) { return *types::ParseIso8601(iso); }
std::string Ms(const char* iso) {
    return std::to_string(types::ToEpochMillis(At(iso)));
}

// Answers every request with `reply` and keeps the requests.
class FakeHttp : public net::HttpClient {
   public:
    std::function<types::Result<net::HttpResponse>(const net::HttpRequest&)>
        reply;
    std::vector<net::HttpRequest> requests;

    types::Result<net::HttpResponse> Send(const net::HttpRequest& r) override {
        std::lock_guard lock(mMutex);
        requests.push_back(r);
        return reply(r);
    }
    // For a test whose requests come from another thread (the daily bar
    // poller): the requests to `path` so far.
    std::vector<net::HttpRequest> To(std::string_view path) {
        std::lock_guard lock(mMutex);
        std::vector<net::HttpRequest> out;
        for (const auto& r : requests) {
            if (r.url.ends_with(path)) {
                out.push_back(r);
            }
        }
        return out;
    }

   private:
    std::mutex mMutex;
};

// A candle as Schwab sends it, opening at `iso`.
std::string Candle(const char* iso, const char* close = "100.5") {
    return R"({"open":100,"high":101.25,"low":99.5,"close":)" +
           std::string(close) + R"(,"volume":1200,"datetime":)" + Ms(iso) + "}";
}

std::string Candles(const std::vector<std::string>& candles) {
    std::string body = R"({"symbol":"SPY","empty":false,"candles":[)";
    for (std::size_t i = 0; i < candles.size(); ++i) {
        body += (i ? "," : "") + candles[i];
    }
    return body + "]}";
}

class SchwabDataSourceTest : public ::testing::Test {
   protected:
    void SetUp() override {
        mDir = std::filesystem::temp_directory_path() /
               ("kestrel-schwab-data-" +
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
        mHttp->reply = [](const net::HttpRequest&) {
            return types::Result<net::HttpResponse>(
                net::HttpResponse{200, Candles({}), {}});
        };
    }
    void TearDown() override { std::filesystem::remove_all(mDir); }

    SchwabDataSource Source(bool extended_hours = false) {
        SchwabDataSource::Options options;
        options.extended_hours = extended_hours;
        options.base_url = "https://api.test/marketdata/v1";
        options.clock = [this] { return mNow; };
        options.sleeper = [this](std::chrono::milliseconds d) {
            mSlept.push_back(d);
        };
        return SchwabDataSource(
            std::make_shared<SchwabApi>(mAuth, mHttp,
                                        SchwabApi::Options{1000, 1000}),
            std::move(options));
    }
    void Reply(std::string body) {
        mHttp->reply = [body](const net::HttpRequest&) {
            return types::Result<net::HttpResponse>(
                net::HttpResponse{200, body, {}});
        };
    }

    std::filesystem::path mDir;
    std::shared_ptr<SchwabAuth> mAuth;
    std::shared_ptr<FakeHttp> mHttp;
    types::Timestamp mNow = At("2026-11-04T01:00:00Z");
    std::vector<std::chrono::milliseconds> mSlept;
};

types::Result<net::HttpResponse> Status(int status, std::string body = "") {
    return std::unexpected(net::ErrorFromHttpStatus(
        net::HttpResponse{status, std::move(body), {}}));
}

TEST_F(SchwabDataSourceTest, TrimsTheDaySchwabSendsToTheRange) {
    // Schwab answers a few minutes with the whole day.
    Reply(Candles(
        {Candle("2026-11-03T14:30:00Z"), Candle("2026-11-03T14:31:00Z"),
         Candle("2026-11-03T14:32:00Z"), Candle("2026-11-03T14:33:00Z")}));
    auto bars =
        Source().GetBars("SPY", Timeframe::kM1, At("2026-11-03T14:31:00Z"),
                         At("2026-11-03T14:33:00Z"));
    ASSERT_OK(bars);
    ASSERT_EQ(bars->size(), 2u);
    EXPECT_EQ((*bars)[0].open_time, At("2026-11-03T14:31:00Z"));
    EXPECT_EQ((*bars)[0].high, types::Decimal(10125, 2));
    EXPECT_EQ((*bars)[0].close, types::Decimal(1005, 1));
    EXPECT_EQ((*bars)[0].volume, types::Decimal::FromInt(1200));
    EXPECT_EQ((*bars)[1].open_time, At("2026-11-03T14:32:00Z"));

    ASSERT_EQ(mHttp->requests.size(), 1u);
    const auto& r = mHttp->requests[0];
    EXPECT_EQ(r.url, "https://api.test/marketdata/v1/pricehistory");
    EXPECT_EQ(r.query.at("symbol"), "SPY");
    EXPECT_EQ(r.query.at("periodType"), "day");
    EXPECT_EQ(r.query.at("frequencyType"), "minute");
    EXPECT_EQ(r.query.at("frequency"), "1");
    // A day further either side.
    EXPECT_EQ(r.query.at("startDate"), Ms("2026-11-02T14:31:00Z"));
    EXPECT_EQ(r.query.at("endDate"), Ms("2026-11-04T14:33:00Z"));
    // Schwab's default is true, so it is always sent.
    EXPECT_EQ(r.query.at("needExtendedHoursData"), "false");
    EXPECT_EQ(r.headers.at("Authorization"), "Bearer access");
}

TEST_F(SchwabDataSourceTest, AsksForExtendedHoursWhenSet) {
    ASSERT_OK(Source(true).GetBars("SPY", Timeframe::kM5,
                                   At("2026-11-03T00:00:00Z"),
                                   At("2026-11-04T00:00:00Z")));
    ASSERT_EQ(mHttp->requests.size(), 1u);
    EXPECT_EQ(mHttp->requests[0].query.at("needExtendedHoursData"), "true");
    EXPECT_EQ(mHttp->requests[0].query.at("frequency"), "5");
}

TEST_F(SchwabDataSourceTest, PagesMinuteBarsTenDaysAtATime) {
    // Every page also carries a bar from the next page's days, as the padded
    // requests overlap; each bar is kept once.
    Reply(
        Candles({Candle("2026-10-05T14:30:00Z"), Candle("2026-10-16T14:30:00Z"),
                 Candle("2026-10-26T14:30:00Z")}));
    auto bars =
        Source().GetBars("SPY", Timeframe::kM1, At("2026-10-05T00:00:00Z"),
                         At("2026-10-30T00:00:00Z"));
    ASSERT_OK(bars);
    ASSERT_EQ(mHttp->requests.size(), 3u);
    EXPECT_EQ(mHttp->requests[0].query.at("startDate"),
              Ms("2026-10-04T00:00:00Z"));
    EXPECT_EQ(mHttp->requests[0].query.at("endDate"),
              Ms("2026-10-16T00:00:00Z"));
    EXPECT_EQ(mHttp->requests[1].query.at("startDate"),
              Ms("2026-10-14T00:00:00Z"));
    EXPECT_EQ(mHttp->requests[2].query.at("endDate"),
              Ms("2026-10-31T00:00:00Z"));
    ASSERT_EQ(bars->size(), 3u);
    EXPECT_EQ((*bars)[0].open_time, At("2026-10-05T14:30:00Z"));
    EXPECT_EQ((*bars)[2].open_time, At("2026-10-26T14:30:00Z"));
}

TEST_F(SchwabDataSourceTest,
       DailyBarsOpenAtMidnightUtcAndTheFormingOneIsDropped) {
    // Schwab stamps them midnight Central: 06:00 UTC in winter, 05:00 in
    // summer (and 05:00 for the newest).
    mNow = At("2026-11-03T18:00:00Z");  // Tuesday's session is open
    Reply(
        Candles({Candle("2026-10-30T05:00:00Z"), Candle("2026-11-02T06:00:00Z"),
                 Candle("2026-11-03T05:00:00Z")}));
    auto bars =
        Source().GetBars("SPY", Timeframe::kD1, At("2026-10-30T00:00:00Z"),
                         At("2026-11-04T00:00:00Z"));
    ASSERT_OK(bars);
    ASSERT_EQ(bars->size(), 2u);
    EXPECT_EQ((*bars)[0].open_time, At("2026-10-30T00:00:00Z"));
    EXPECT_EQ((*bars)[1].open_time, At("2026-11-02T00:00:00Z"));
    ASSERT_EQ(mHttp->requests.size(), 1u);
    EXPECT_EQ(mHttp->requests[0].query.at("periodType"), "year");
    EXPECT_EQ(mHttp->requests[0].query.at("frequencyType"), "daily");
    EXPECT_FALSE(mHttp->requests[0].query.contains("needExtendedHoursData"));
}

TEST_F(SchwabDataSourceTest, AMonthlyBarClosesAtTheNextMonth) {
    mNow = At("2026-11-03T18:00:00Z");
    Reply(Candles(
        {Candle("2026-10-01T05:00:00Z"), Candle("2026-11-01T05:00:00Z")}));
    auto bars =
        Source().GetBars("SPY", Timeframe::kMo1, At("2026-01-01T00:00:00Z"),
                         At("2026-12-01T00:00:00Z"));
    ASSERT_OK(bars);
    ASSERT_EQ(bars->size(), 1u);  // November is still forming
    EXPECT_EQ((*bars)[0].open_time, At("2026-10-01T00:00:00Z"));
    EXPECT_EQ(mHttp->requests[0].query.at("frequencyType"), "monthly");
}

TEST_F(SchwabDataSourceTest, ReadsPricesExactlyAndMapsShareClasses) {
    Reply(Candles({Candle("2026-11-02T06:00:00Z", "559.5779")}));
    auto bars =
        Source().GetBars("BRK.B", Timeframe::kD1, At("2026-11-02T00:00:00Z"),
                         At("2026-11-03T00:00:00Z"));
    ASSERT_OK(bars);
    ASSERT_EQ(bars->size(), 1u);
    EXPECT_EQ((*bars)[0].close, types::Decimal(5595779, 4));
    EXPECT_EQ(mHttp->requests[0].query.at("symbol"), "BRK/B");
}

TEST_F(SchwabDataSourceTest, AnEmptyAnswerIsNoBars) {
    // What Schwab sends for an unknown symbol, or days before its history.
    Reply(R"({"symbol":"NOSUCH","empty":true,"candles":[]})");
    auto bars =
        Source().GetBars("NOSUCH", Timeframe::kM1, At("2026-11-03T14:30:00Z"),
                         At("2026-11-03T15:00:00Z"));
    ASSERT_OK(bars);
    EXPECT_TRUE(bars->empty());
}

TEST_F(SchwabDataSourceTest, ReportsErrorsAndMalformedAnswers) {
    mHttp->reply = [](const net::HttpRequest&) {
        return types::Result<net::HttpResponse>(
            std::unexpected(net::ErrorFromHttpStatus(net::HttpResponse{
                400,
                R"({"errors":[{"status":"400","title":"Bad Request",)"
                R"("detail":"When periodType=day valid values for )"
                R"(frequencyType are: minute"}]})",
                {}})));
    };
    auto refused =
        Source().GetBars("SPY", Timeframe::kM1, At("2026-11-03T14:30:00Z"),
                         At("2026-11-03T15:00:00Z"));
    ASSERT_FALSE(refused.has_value());
    EXPECT_NE(refused.error().message.find("schwab pricehistory SPY"),
              std::string::npos);
    EXPECT_EQ(refused.error().http_status, 400);

    for (
        const char* body :
        {"[]", R"({"candles":{}})",
         R"({"candles":[{"open":1,"high":1,"low":1,"close":1,"volume":1}]})",
         R"({"candles":[{"open":1,"high":1,"low":1,"volume":1,"datetime":1793629800000}]})"}) {
        Reply(body);
        auto bad =
            Source().GetBars("SPY", Timeframe::kM1, At("2026-11-03T14:30:00Z"),
                             At("2026-11-03T15:00:00Z"));
        ASSERT_FALSE(bad.has_value()) << body;
        EXPECT_EQ(bad.error().category, types::ErrorCategory::kParse) << body;
    }
}

TEST_F(SchwabDataSourceTest, RetriesAPageThatFailsTransiently) {
    // Two pages of minute bars; the second fails twice (429, then 503).
    int calls = 0;
    mHttp->reply = [&calls](const net::HttpRequest&) {
        ++calls;
        if (calls == 2) {
            auto limited =
                net::ErrorFromHttpStatus(net::HttpResponse{429, "", {}});
            limited.retry_after = std::chrono::seconds(3);
            return types::Result<net::HttpResponse>(std::unexpected(limited));
        }
        if (calls == 3) {
            return Status(503);
        }
        return types::Result<net::HttpResponse>(net::HttpResponse{
            200, Candles({Candle("2026-10-20T14:30:00Z")}), {}});
    };
    auto bars =
        Source().GetBars("SPY", Timeframe::kM1, At("2026-10-15T00:00:00Z"),
                         At("2026-11-03T00:00:00Z"));
    ASSERT_OK(bars);
    EXPECT_EQ(bars->size(), 1u);
    EXPECT_EQ(calls, 4);
    ASSERT_EQ(mSlept.size(), 2u);
    EXPECT_GE(mSlept[0], std::chrono::seconds(3));  // Retry-After honoured
}

TEST_F(SchwabDataSourceTest,
       GivesUpAfterTheLastAttemptAndNeverRetriesARefusal) {
    int calls = 0;
    mHttp->reply = [&calls](const net::HttpRequest&) {
        ++calls;
        return Status(500);
    };
    auto failed =
        Source().GetBars("SPY", Timeframe::kM1, At("2026-11-03T14:30:00Z"),
                         At("2026-11-03T15:00:00Z"));
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(calls, util::RetryPolicy{}.max_attempts);

    calls = 0;
    mHttp->reply = [&calls](const net::HttpRequest&) {
        ++calls;
        return Status(400);
    };
    EXPECT_FALSE(Source().GetBars("SPY", Timeframe::kM1,
                                  At("2026-11-03T14:30:00Z"),
                                  At("2026-11-03T15:00:00Z")));
    EXPECT_EQ(calls, 1);
}

// As Schwab answers /pricehistory when startDate precedes a symbol's listing
// (or the Unix epoch), typo included.
constexpr const char* kStartDateRefused =
    R"({"errors":[{"status":"400","title":"Bad Request",)"
    R"("detail":"StartDate must be miliseconds from epoch"}]})";

// Serves `candles` (each at an exact timestamp) for requests whose startDate
// is at or after `listing`, and refuses earlier or negative starts with
// Schwab's StartDate 400.
auto ServeFromListing(types::Timestamp listing,
                      std::vector<std::pair<const char*, const char*>> series) {
    const std::int64_t cutoff = types::ToEpochMillis(listing);
    return [cutoff, series = std::move(series)](const net::HttpRequest& r)
               -> types::Result<net::HttpResponse> {
        const std::int64_t start_ms = std::stoll(r.query.at("startDate"));
        const std::int64_t end_ms = std::stoll(r.query.at("endDate"));
        EXPECT_GE(start_ms, 0);
        EXPECT_LT(start_ms, end_ms);
        if (start_ms < 0 || start_ms < cutoff) {
            return Status(400, kStartDateRefused);
        }
        std::vector<std::string> out;
        for (const auto& [iso, close] : series) {
            const std::int64_t ts = types::ToEpochMillis(At(iso));
            if (ts >= start_ms && ts <= end_ms) {
                out.push_back(Candle(iso, close));
            }
        }
        return net::HttpResponse{200, Candles(out), {}};
    };
}

TEST_F(SchwabDataSourceTest,
       SearchesForwardWhenDailyRequestStartsBeforeListing) {
    // Twenty years asked for on a symbol listed in June 2024: binary-searches
    // to the listing without re-fetching any (startDate, endDate) pair.
    mHttp->reply = ServeFromListing(At("2024-06-17T00:00:00Z"),
                                    {{"2024-06-17T05:00:00Z", "101"},
                                     {"2024-06-18T05:00:00Z", "102"},
                                     {"2026-11-02T06:00:00Z", "150"}});
    auto bars =
        Source().GetBars("IPO", Timeframe::kD1, At("2006-11-10T00:00:00Z"),
                         At("2026-11-04T00:00:00Z"));
    ASSERT_OK(bars);
    ASSERT_EQ(bars->size(), 3u);
    EXPECT_EQ((*bars)[0].open_time, At("2024-06-17T00:00:00Z"));
    EXPECT_EQ((*bars)[0].close, types::Decimal::FromInt(101));
    EXPECT_EQ((*bars)[1].open_time, At("2024-06-18T00:00:00Z"));
    EXPECT_EQ((*bars)[2].open_time, At("2026-11-02T00:00:00Z"));
    EXPECT_LE(mHttp->requests.size(), 16u);

    std::set<std::pair<std::string, std::string>> seen;
    for (const auto& r : mHttp->requests) {
        EXPECT_TRUE(
            seen.emplace(r.query.at("startDate"), r.query.at("endDate")).second)
            << "duplicate fetch for startDate=" << r.query.at("startDate");
    }

    // Also recovers when Schwab's listing cutoff is midnight US Central
    // (05:00 UTC) rather than midnight UTC, keeping the listing day's candle,
    // even when `end` is early on that UTC day (01:00Z < 05:00Z).
    mHttp->requests.clear();
    mHttp->reply = ServeFromListing(At("2024-06-17T05:00:00Z"),
                                    {{"2024-06-17T05:00:00Z", "101"},
                                     {"2024-06-18T05:00:00Z", "102"}});
    auto central =
        Source().GetBars("IPO", Timeframe::kD1, At("2024-01-01T00:00:00Z"),
                         At("2024-07-01T00:00:00Z"));
    ASSERT_OK(central);
    ASSERT_EQ(central->size(), 2u);
    EXPECT_EQ((*central)[0].open_time, At("2024-06-17T00:00:00Z"));

    mHttp->requests.clear();
    auto early_end =
        Source().GetBars("IPO", Timeframe::kD1, At("2024-06-01T00:00:00Z"),
                         At("2024-06-17T01:00:00Z"));
    ASSERT_OK(early_end);
    ASSERT_EQ(early_end->size(), 1u);
    EXPECT_EQ((*early_end)[0].open_time, At("2024-06-17T00:00:00Z"));
}

TEST_F(SchwabDataSourceTest,
       SearchesForwardAcrossIntradayPagesStartingBeforeListing) {
    // Four 10-day pages: the first precedes the listing (skipped in one end
    // probe), the second holds the market-open listing, and the later pages
    // clamp their padded starts to the discovered listing so they succeed at
    // once.
    mHttp->reply = ServeFromListing(At("2026-10-20T13:30:00Z"),
                                    {{"2026-10-20T13:30:00Z", "50"},
                                     {"2026-10-20T13:35:00Z", "51"},
                                     {"2026-10-26T14:00:00Z", "52"},
                                     {"2026-11-02T15:00:00Z", "53"}});
    auto bars =
        Source().GetBars("IPO", Timeframe::kM5, At("2026-10-01T00:00:00Z"),
                         At("2026-11-04T00:00:00Z"));
    ASSERT_OK(bars);
    ASSERT_EQ(bars->size(), 4u);
    EXPECT_EQ((*bars)[0].open_time, At("2026-10-20T13:30:00Z"));
    EXPECT_EQ((*bars)[3].open_time, At("2026-11-02T15:00:00Z"));

    // Page 1 ([Oct 1, Oct 11)): initial + end probe = 2 requests.
    ASSERT_GE(mHttp->requests.size(), 4u);
    EXPECT_EQ(mHttp->requests[0].query.at("startDate"),
              Ms("2026-09-30T00:00:00Z"));
    EXPECT_EQ(mHttp->requests[1].query.at("startDate"),
              Ms("2026-10-10T23:59:59.999Z"));
    // The last two pages ([Oct 21, Oct 31) and [Oct 31, Nov 4)) each take one
    // request; page 3's 1-day pad is clamped at the listing (Oct 20 13:30Z).
    const auto n = mHttp->requests.size();
    EXPECT_EQ(mHttp->requests[n - 2].query.at("startDate"),
              Ms("2026-10-20T13:30:00Z"));
    EXPECT_EQ(mHttp->requests[n - 1].query.at("startDate"),
              Ms("2026-10-30T00:00:00Z"));
}

TEST_F(SchwabDataSourceTest, ClampsStartsBeforeUnixEpoch) {
    // A range wholly at or before 1970-01-01T00:00:00Z returns empty without
    // calling Schwab; inverted pre-1970 bounds are still invalid.
    auto pre_epoch =
        Source().GetBars("SPY", Timeframe::kD1, At("1960-01-01T00:00:00Z"),
                         At("1970-01-01T00:00:00Z"));
    ASSERT_OK(pre_epoch);
    EXPECT_TRUE(pre_epoch->empty());
    EXPECT_FALSE(Source().GetBars("SPY", Timeframe::kD1,
                                  At("1965-01-01T00:00:00Z"),
                                  At("1960-01-01T00:00:00Z")));
    EXPECT_TRUE(mHttp->requests.empty());

    // A start on 1970-01-01 whose 1-day pad would cross below 0 clamps
    // startDate to 0.
    Reply(Candles({Candle("1970-01-02T06:00:00Z", "10")}));
    auto jan_1970 =
        Source().GetBars("SPY", Timeframe::kD1, At("1970-01-01T12:00:00Z"),
                         At("1970-01-05T00:00:00Z"));
    ASSERT_OK(jan_1970);
    ASSERT_EQ(jan_1970->size(), 1u);
    ASSERT_EQ(mHttp->requests.size(), 1u);
    EXPECT_EQ(mHttp->requests[0].query.at("startDate"), "0");

    // A 1961 start (as RecentBars asks for `bars 1d 3000` at max_span) clamps
    // to 0, never sends a negative startDate, and still recovers to a 2024
    // listing.
    mHttp->requests.clear();
    mHttp->reply = ServeFromListing(At("2024-06-15T00:00:00Z"),
                                    {{"2024-06-17T05:00:00Z", "200"},
                                     {"2026-11-02T06:00:00Z", "250"}});
    auto from_1961 =
        Source().GetBars("IPO", Timeframe::kD1, At("1961-02-15T00:00:00Z"),
                         At("2026-11-04T00:00:00Z"));
    ASSERT_OK(from_1961);
    ASSERT_EQ(from_1961->size(), 2u);
    EXPECT_EQ((*from_1961)[0].open_time, At("2024-06-17T00:00:00Z"));
    EXPECT_EQ((*from_1961)[1].open_time, At("2026-11-02T00:00:00Z"));
    ASSERT_FALSE(mHttp->requests.empty());
    EXPECT_EQ(mHttp->requests[0].query.at("startDate"), "0");
    for (const auto& r : mHttp->requests) {
        EXPECT_FALSE(r.query.at("startDate").starts_with('-'))
            << r.query.at("startDate");
    }
}

TEST_F(SchwabDataSourceTest, ReturnsEmptyWhenWholeRangePrecedesListing) {
    mHttp->reply = ServeFromListing(At("2025-06-16T00:00:00Z"),
                                    {{"2025-06-16T05:00:00Z", "100"}});
    testing::ErrorLines warnings(spdlog::level::warn);
    auto before =
        Source().GetBars("IPO", Timeframe::kD1, At("2020-01-01T00:00:00Z"),
                         At("2025-06-16T00:00:00Z"));
    ASSERT_OK(before);
    EXPECT_TRUE(before->empty());
    // Initial request + one end-of-range probe.
    EXPECT_EQ(mHttp->requests.size(), 2u);
    // Not silent: were Schwab to refuse every start, this is the trace.
    EXPECT_EQ(warnings.Count("IPO 1d refused every start from "
                             "2020-01-01T00:00:00"),
              1u);
}

TEST_F(SchwabDataSourceTest, LogsWhereAYoungSymbolsHistoryStarts) {
    mHttp->reply = ServeFromListing(At("2024-06-17T00:00:00Z"),
                                    {{"2024-06-17T05:00:00Z", "101"}});
    testing::ErrorLines lines(spdlog::level::info);
    auto bars =
        Source().GetBars("IPO", Timeframe::kD1, At("2024-01-01T00:00:00Z"),
                         At("2024-07-01T00:00:00Z"));
    ASSERT_OK(bars);
    ASSERT_EQ(bars->size(), 1u);
    EXPECT_EQ(lines.Count("IPO 1d refused starts before "
                          "2024-06-17T00:00:00.000Z as before the listing"),
              1u);
    EXPECT_EQ(lines.Count("refused every start"), 0u);

    // A start accepted with no candles in the range (here the listing's
    // first days have none) is no refusal of every start.
    testing::ErrorLines empty(spdlog::level::info);
    mHttp->reply = ServeFromListing(At("2024-06-17T00:00:00Z"), {});
    auto none =
        Source().GetBars("IPO", Timeframe::kD1, At("2024-01-01T00:00:00Z"),
                         At("2024-07-01T00:00:00Z"));
    ASSERT_OK(none);
    EXPECT_TRUE(none->empty());
    EXPECT_EQ(empty.Count("refused every start"), 0u);
    EXPECT_EQ(empty.Count("IPO 1d refused starts before 2024-06-17"), 1u);

    // A symbol with all its history logs neither.
    testing::ErrorLines quiet(spdlog::level::info);
    Reply(Candles({Candle("2024-06-17T05:00:00Z", "10")}));
    ASSERT_OK(Source().GetBars("SPY", Timeframe::kD1,
                               At("2024-06-01T00:00:00Z"),
                               At("2024-07-01T00:00:00Z")));
    EXPECT_EQ(quiet.Count("refused"), 0u);
}

TEST_F(SchwabDataSourceTest, RecentBarsReturnsAvailableBarsForYoungSymbol) {
    // End-to-end `bars 1d 3000` on a symbol listed a year ago.
    mHttp->reply = ServeFromListing(At("2025-11-03T00:00:00Z"),
                                    {{"2025-11-03T06:00:00Z", "100"},
                                     {"2025-11-04T06:00:00Z", "101"},
                                     {"2026-11-02T06:00:00Z", "140"}});
    auto source = Source();
    auto bars = RecentBars(source, "IPO", Timeframe::kD1, 3000, mNow);
    ASSERT_OK(bars);
    ASSERT_EQ(bars->size(), 3u);
    EXPECT_EQ((*bars)[0].open_time, At("2025-11-03T00:00:00Z"));
    EXPECT_EQ((*bars)[1].open_time, At("2025-11-04T00:00:00Z"));
    EXPECT_EQ((*bars)[2].open_time, At("2026-11-02T00:00:00Z"));
}

TEST_F(SchwabDataSourceTest, NonStartDateBadRequestsStillFailImmediately) {
    mHttp->reply = [](const net::HttpRequest&) {
        return Status(400,
                      R"({"errors":[{"status":"400","title":"Bad Request",)"
                      R"("detail":"Invalid symbol parameter"}]})");
    };
    auto bad =
        Source().GetBars("SPY", Timeframe::kD1, At("2020-01-01T00:00:00Z"),
                         At("2026-11-04T00:00:00Z"));
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().category, types::ErrorCategory::kRejected);
    EXPECT_EQ(bad.error().http_status, 400);
    EXPECT_EQ(mHttp->requests.size(), 1u);

    // Nor does a 400 that names startDate for another reason.
    mHttp->requests.clear();
    mHttp->reply = [](const net::HttpRequest&) {
        return Status(400,
                      R"({"errors":[{"status":"400","title":"Bad Request",)"
                      R"("detail":"startDate must precede endDate"}]})");
    };
    auto other =
        Source().GetBars("SPY", Timeframe::kD1, At("2020-01-01T00:00:00Z"),
                         At("2026-11-04T00:00:00Z"));
    ASSERT_FALSE(other.has_value());
    EXPECT_EQ(other.error().http_status, 400);
    EXPECT_EQ(mHttp->requests.size(), 1u);

    // A non-StartDate failure on the end-of-chunk probe or mid-search stops
    // immediately with the pricehistory prefix instead of masking the error.
    int probe_calls = 0;
    mHttp->requests.clear();
    mHttp->reply = [&probe_calls](const net::HttpRequest&) {
        return ++probe_calls == 1 ? Status(400, kStartDateRefused)
                                  : Status(403, "Forbidden");
    };
    auto probe_err =
        Source().GetBars("IPO", Timeframe::kD1, At("2020-01-01T00:00:00Z"),
                         At("2026-11-04T00:00:00Z"));
    ASSERT_FALSE(probe_err.has_value());
    EXPECT_EQ(probe_err.error().category, types::ErrorCategory::kAuth);
    EXPECT_NE(probe_err.error().message.find("schwab pricehistory IPO: "),
              std::string::npos);
    EXPECT_EQ(probe_calls, 2);

    int search_calls = 0;
    mHttp->requests.clear();
    mHttp->reply = [&search_calls](const net::HttpRequest&) {
        ++search_calls;
        if (search_calls == 1) {
            return Status(400, kStartDateRefused);
        }
        if (search_calls == 2) {
            return types::Result<net::HttpResponse>(
                net::HttpResponse{200, Candles({}), {}});
        }
        return Status(400, "Bad frequencyType");
    };
    auto search_err =
        Source().GetBars("IPO", Timeframe::kD1, At("2020-01-01T00:00:00Z"),
                         At("2026-11-04T00:00:00Z"));
    ASSERT_FALSE(search_err.has_value());
    EXPECT_EQ(search_err.error().category, types::ErrorCategory::kRejected);
    EXPECT_NE(search_err.error().message.find("schwab pricehistory IPO: "),
              std::string::npos);
    EXPECT_EQ(search_calls, 3);
}

TEST_F(SchwabDataSourceTest, RefinesSubMinuteListingCutoffWithoutDuplicates) {
    mHttp->reply = ServeFromListing(At("2026-11-03T14:30:12.345Z"),
                                    {{"2026-11-03T14:31:00Z", "75"}});
    auto bars =
        Source().GetBars("IPO", Timeframe::kM1, At("2026-11-03T14:00:00Z"),
                         At("2026-11-03T15:00:00Z"));
    ASSERT_OK(bars);
    ASSERT_EQ(bars->size(), 1u);
    EXPECT_EQ((*bars)[0].open_time, At("2026-11-03T14:31:00Z"));

    std::set<std::pair<std::string, std::string>> seen;
    for (const auto& r : mHttp->requests) {
        EXPECT_TRUE(
            seen.emplace(r.query.at("startDate"), r.query.at("endDate")).second)
            << "duplicate fetch for startDate=" << r.query.at("startDate");
    }
}

// As /markets answered on Nov 5 2026.
constexpr const char* kOpenDay =
    R"({"equity":{"EQ":{"date":"2026-11-05","marketType":"EQUITY",)"
    R"("product":"EQ","productName":"equity","isOpen":true,"sessionHours":)"
    R"({"preMarket":[{"start":"2026-11-05T07:00:00-05:00","end":)"
    R"("2026-11-05T09:30:00-05:00"}],"regularMarket":[{"start":)"
    R"("2026-11-05T09:30:00-05:00","end":"2026-11-05T16:00:00-05:00"}],)"
    R"("postMarket":[{"start":"2026-11-05T16:00:00-05:00","end":)"
    R"("2026-11-05T20:00:00-05:00"}]}}}})";
constexpr const char* kClosedDay =
    R"({"equity":{"equity":{"date":"2026-11-26","marketType":"EQUITY",)"
    R"("product":"equity","isOpen":false}}})";

TEST(SchwabCalendar, ParsesTheMarketHours) {
    auto open = SchwabCalendar::ParseMarketHours(kOpenDay);
    ASSERT_OK(open);
    ASSERT_TRUE(*open);
    EXPECT_EQ((*open)->pre_open, At("2026-11-05T12:00:00Z"));
    EXPECT_EQ((*open)->open, At("2026-11-05T14:30:00Z"));
    EXPECT_EQ((*open)->close, At("2026-11-05T21:00:00Z"));
    EXPECT_EQ((*open)->post_close, At("2026-11-06T01:00:00Z"));
    // The same as the rules have it.
    EXPECT_EQ(**open, *types::UsEquityCalendar().On(std::chrono::year_month_day{
                          std::chrono::year{2026}, std::chrono::November,
                          std::chrono::day{5}}));

    auto closed = SchwabCalendar::ParseMarketHours(kClosedDay);
    ASSERT_OK(closed);
    EXPECT_FALSE(*closed);

    for (const char* bad :
         {"[]", R"({"option":{}})", R"({"equity":{"EQ":{"isOpen":"yes"}}})",
          R"({"equity":{"EQ":{"isOpen":true,"sessionHours":{}}}})"}) {
        EXPECT_FALSE(SchwabCalendar::ParseMarketHours(bad)) << bad;
    }
}

class SchwabCalendarTest : public SchwabDataSourceTest {
   protected:
    // Answers each /markets request for its own date: open from 09:30 to
    // `close` (New York, EST), or closed.
    void ReplyOpen(const std::string& close = "16:00") {
        mHttp->reply = [close](const net::HttpRequest& r) {
            const std::string d = r.query.at("date");
            const std::string body =
                R"({"equity":{"EQ":{"isOpen":true,"sessionHours":{)"
                R"("regularMarket":[{"start":")" +
                d + R"(T09:30:00-05:00","end":")" + d + "T" + close +
                R"(:00-05:00"}]}}}})";
            return types::Result<net::HttpResponse>(
                net::HttpResponse{200, body, {}});
        };
    }
    SchwabCalendar Calendar() {
        return SchwabCalendar(std::make_shared<SchwabApi>(
                                  mAuth, mHttp, SchwabApi::Options{1000, 1000}),
                              "https://api.test/marketdata/v1",
                              [this] { return mNow; });
    }
    using year_month_day = std::chrono::year_month_day;
    static std::chrono::year_month_day Date(int y, unsigned m, unsigned d) {
        return std::chrono::year{y} / std::chrono::month{m} /
               std::chrono::day{d};
    }
};

// The calendar answers from the rules at once and asks Schwab in the
// background; WaitForRequests lets a test see the answer land. (The fakes
// are only touched while the calendar's thread is idle.)
TEST_F(SchwabCalendarTest, AsksSchwabOncePerDateInItsWindowInTheBackground) {
    mNow = At("2026-11-05T15:00:00Z");
    Reply(kOpenDay);
    const auto calendar = Calendar();
    ASSERT_TRUE(calendar.On(Date(2026, 11, 5)));  // the rules, at once
    calendar.WaitForRequests();
    ASSERT_TRUE(calendar.On(Date(2026, 11, 5)));  // Schwab's, remembered
    calendar.WaitForRequests();
    ASSERT_EQ(mHttp->requests.size(), 1u);
    EXPECT_EQ(mHttp->requests[0].url, "https://api.test/marketdata/v1/markets");
    EXPECT_EQ(mHttp->requests[0].query.at("markets"), "equity");
    EXPECT_EQ(mHttp->requests[0].query.at("date"), "2026-11-05");

    // The window's edges: 6 days back and 364 ahead are asked about, 7 back
    // and 365 ahead are not.
    ReplyOpen();  // each date's own hours
    for (const auto& date : {Date(2026, 10, 30), Date(2027, 11, 4)}) {
        ASSERT_TRUE(calendar.On(date)) << date;  // trading days by the rules
    }
    calendar.WaitForRequests();
    EXPECT_EQ(mHttp->requests.size(), 3u);
    EXPECT_TRUE(calendar.On(Date(2026, 10, 29)));
    EXPECT_TRUE(calendar.On(Date(2027, 11, 5)));
    calendar.WaitForRequests();
    EXPECT_EQ(mHttp->requests.size(), 3u);
}

TEST_F(SchwabCalendarTest, NeverAsksAboutADayTheRulesClose) {
    mNow = At("2026-11-05T15:00:00Z");
    ReplyOpen();
    const auto calendar = Calendar();
    EXPECT_FALSE(calendar.On(Date(2026, 11, 7)));   // a Saturday
    EXPECT_FALSE(calendar.On(Date(2026, 11, 26)));  // Thanksgiving
    EXPECT_FALSE(calendar.On(Date(2027, 1, 1)));    // Schwab: "open"
    calendar.WaitForRequests();
    EXPECT_TRUE(mHttp->requests.empty());
}

TEST_F(SchwabCalendarTest, SchwabCanOnlyRestrictADay) {
    mNow = At("2026-11-05T15:00:00Z");
    const auto calendar = Calendar();
    const auto settled = [&](year_month_day date) {
        (void)calendar.On(date);
        calendar.WaitForRequests();
        return calendar.On(date);
    };
    // A day the rules say trades, which Schwab says is closed (an
    // unscheduled closure): closed.
    Reply(kClosedDay);
    EXPECT_FALSE(settled(Date(2026, 11, 10)));
    // An early close Schwab does not know of stays early.
    ReplyOpen();
    const auto early = settled(Date(2026, 12, 24));
    ASSERT_TRUE(early);
    EXPECT_EQ(early->close, At("2026-12-24T18:00:00Z"));
    // An early close only Schwab knows of is followed.
    ReplyOpen("12:00");
    const auto shortened = settled(Date(2026, 12, 1));
    ASSERT_TRUE(shortened);
    EXPECT_EQ(shortened->close, At("2026-12-01T17:00:00Z"));
    // So is a delayed open, each time the more restrictive one: Schwab's
    // 11:00 open, and with no pre- or after-market in its answer, none.
    mHttp->reply = [](const net::HttpRequest& r) {
        const std::string d = r.query.at("date");
        return types::Result<net::HttpResponse>(net::HttpResponse{
            200,
            R"({"equity":{"EQ":{"isOpen":true,"sessionHours":{)"
            R"("regularMarket":[{"start":")" +
                d + R"(T11:00:00-05:00","end":")" + d +
                R"(T16:00:00-05:00"}]}}}})",
            {}});
    };
    const auto delayed = settled(Date(2026, 12, 2));
    ASSERT_TRUE(delayed);
    EXPECT_EQ(delayed->pre_open, At("2026-12-02T16:00:00Z"));
    EXPECT_EQ(delayed->open, At("2026-12-02T16:00:00Z"));
    EXPECT_EQ(delayed->close, At("2026-12-02T21:00:00Z"));
    EXPECT_EQ(delayed->post_close, At("2026-12-02T21:00:00Z"));
}

TEST_F(SchwabCalendarTest, HoursForAnotherDateAreNotUsed) {
    mNow = At("2026-11-05T15:00:00Z");
    Reply(kOpenDay);  // Nov 5's hours, whatever is asked
    const auto calendar = Calendar();
    (void)calendar.On(Date(2026, 11, 10));
    calendar.WaitForRequests();
    const auto day = calendar.On(Date(2026, 11, 10));
    ASSERT_TRUE(day);  // the rules
    EXPECT_EQ(day->open, At("2026-11-10T14:30:00Z"));
}

TEST_F(SchwabCalendarTest, FallsBackToTheRulesAndRetriesLater) {
    mNow = At("2026-11-05T15:00:00Z");
    mHttp->reply = [](const net::HttpRequest&) {
        return types::Result<net::HttpResponse>(std::unexpected(
            net::ErrorFromHttpStatus(net::HttpResponse{503, "", {}})));
    };
    const auto calendar = Calendar();
    EXPECT_TRUE(calendar.On(Date(2026, 11, 6)));  // the rules: a Friday
    calendar.WaitForRequests();
    EXPECT_TRUE(calendar.On(Date(2026, 11, 6)));  // failed: still the rules
    EXPECT_TRUE(calendar.On(Date(2026, 11, 9)));
    calendar.WaitForRequests();
    EXPECT_EQ(mHttp->requests.size(), 1u);  // not asked again for 10 minutes

    mNow += std::chrono::minutes(11);
    Reply(kClosedDay);
    (void)calendar.On(Date(2026, 11, 6));
    calendar.WaitForRequests();
    EXPECT_FALSE(calendar.On(Date(2026, 11, 6)));  // asked again: Schwab's
    EXPECT_EQ(mHttp->requests.size(), 2u);
}

TEST(SchwabCalendar, AMalformedSessionTimeIsAnError) {
    // Absent pre- and after-market sessions are fine; malformed ones are not.
    for (const char* bad :
         {R"({"equity":{"EQ":{"isOpen":true,"sessionHours":{"regularMarket":)"
          R"([{"start":"2026-11-05T09:30:00-05:00","end":)"
          R"("2026-11-05T16:00:00-05:00"}],"preMarket":[{"start":"7am"}]}}}})",
          R"({"equity":{"EQ":{"isOpen":true,"sessionHours":{"regularMarket":)"
          R"([{"start":"2026-11-05T09:30:00-05:00","end":)"
          R"("2026-11-05T16:00:00-05:00"}],"postMarket":[]}}}})"}) {
        EXPECT_FALSE(SchwabCalendar::ParseMarketHours(bad)) << bad;
    }
}

TEST_F(SchwabDataSourceTest, HoursFollowExtendedHours) {
    mHttp->reply = [](const net::HttpRequest& r) {
        return types::Result<net::HttpResponse>(net::HttpResponse{
            200, r.url.ends_with("/markets") ? kOpenDay : Candles({}), {}});
    };
    const auto regular = Source().Hours();
    EXPECT_FALSE(regular->IsAlwaysOpen());
    EXPECT_FALSE(regular->Extended());
    EXPECT_TRUE(Source(true).Hours()->Extended());
}

TEST_F(SchwabDataSourceTest, RefusesTimeframesSchwabLacksAndBadRanges) {
    EXPECT_FALSE(Source()
                     .GetBars("SPY", Timeframe::kH1, At("2026-11-03T00:00:00Z"),
                              At("2026-11-04T00:00:00Z"))
                     .has_value());
    EXPECT_FALSE(Source()
                     .GetBars("SPY", Timeframe::kM1, At("2026-11-04T00:00:00Z"),
                              At("2026-11-03T00:00:00Z"))
                     .has_value());
    EXPECT_FALSE(Source()
                     .GetBars("BTC/USD", Timeframe::kM1,
                              At("2026-11-03T00:00:00Z"),
                              At("2026-11-04T00:00:00Z"))
                     .has_value());
    EXPECT_TRUE(mHttp->requests.empty());
}

// /quotes as Schwab answered on Nov 5 2026 (cut down).
std::string QuoteBody(const std::string& key, const std::string& type,
                      const std::string& last) {
    return R"({")" + key + R"(":{"assetMainType":")" + type +
           R"(","assetSubType":"COE","symbol":")" + key +
           R"(","quote":{"lastPrice":)" + last +
           R"(,"bidPrice":1.32,"askPrice":1.36}}})";
}

TEST_F(SchwabDataSourceTest, SymbolInfoChecksTheSymbolWithAQuote) {
    Reply(QuoteBody("BRK/B", "EQUITY", "570.5"));
    auto source = Source();
    auto info = source.GetSymbolInfo("brk.b");
    ASSERT_OK(info);
    EXPECT_EQ(info->symbol, "BRK.B");
    EXPECT_EQ(info->tick_size, types::Decimal(1, 2));
    EXPECT_EQ(info->lot_size, types::Decimal::FromInt(1));
    EXPECT_EQ(info->min_order_size, types::Decimal::FromInt(1));
    EXPECT_TRUE(info->min_notional.IsZero());
    ASSERT_EQ(mHttp->requests.size(), 1u);
    EXPECT_EQ(mHttp->requests[0].url, "https://api.test/marketdata/v1/quotes");
    EXPECT_EQ(mHttp->requests[0].query.at("symbols"), "BRK/B");
    // Cached.
    ASSERT_OK(source.GetSymbolInfo("BRK.B"));
    EXPECT_EQ(mHttp->requests.size(), 1u);
    // Not a stock symbol at all: refused before asking.
    EXPECT_FALSE(source.GetSymbolInfo("BTC/USD").has_value());
    EXPECT_EQ(mHttp->requests.size(), 1u);
}

TEST_F(SchwabDataSourceTest, ASubDollarStockQuotesInHundredthsOfACent) {
    Reply(QuoteBody("TINY", "EQUITY", "0.4321"));
    auto info = Source().GetSymbolInfo("TINY");
    ASSERT_OK(info);
    EXPECT_EQ(info->tick_size, types::Decimal(1, 4));
}

TEST_F(SchwabDataSourceTest, UnknownSymbolsAndOtherAssetsAreRefused) {
    Reply(R"({"errors":{"invalidSymbols":["ZZZZQ"]}})");
    auto unknown = Source().GetSymbolInfo("ZZZZQ");
    ASSERT_FALSE(unknown.has_value());
    EXPECT_EQ(unknown.error().category, types::ErrorCategory::kNotFound);

    Reply(QuoteBody("VFIAX", "MUTUAL_FUND", "600"));
    auto fund = Source().GetSymbolInfo("VFIAX");
    ASSERT_FALSE(fund.has_value());
    EXPECT_EQ(fund.error().category, types::ErrorCategory::kUnsupported);

    // A failed request is an error, not cached.
    mHttp->reply = [](const net::HttpRequest&) { return Status(400); };
    auto source = Source();
    EXPECT_FALSE(source.GetSymbolInfo("SPY"));
    Reply(QuoteBody("SPY", "EQUITY", "728.37"));
    EXPECT_TRUE(source.GetSymbolInfo("SPY"));
}

// Daily bars: StreamBars fetches each day's candle once the day has ended.
class SchwabDailyBarsTest : public SchwabDataSourceTest {
   protected:
    // Stepped clock shared with the data source and daily-bar poller: never
    // advances on its own, and records each timestamp the poller parks until.
    class SteppedClock {
       public:
        explicit SteppedClock(types::Timestamp start)
            : mNowMs(types::ToEpochMillis(start)) {}

        types::Timestamp Now() const {
            return types::FromEpochMillis(
                mNowMs.load(std::memory_order_acquire));
        }

        void Park(types::Timestamp until, std::function<void()> wake) {
            {
                std::lock_guard lock(mMutex);
                mParkedUntil = until;
                mWake = std::move(wake);
            }
            mCv.notify_all();
        }

        std::optional<types::Timestamp> WaitUntilParked() {
            std::unique_lock lock(mMutex);
            if (!mCv.wait_for(lock, 5s,
                              [this] { return mParkedUntil.has_value(); })) {
                return std::nullopt;
            }
            return mParkedUntil;
        }

        void AdvanceTo(types::Timestamp target) {
            std::function<void()> wake;
            {
                std::lock_guard lock(mMutex);
                EXPECT_GE(target, Now());
                mNowMs.store(types::ToEpochMillis(target),
                             std::memory_order_release);
                if (mParkedUntil) {
                    if (target >= *mParkedUntil) {
                        mParkedUntil.reset();
                        wake = std::exchange(mWake, {});
                    } else {
                        wake = mWake;
                    }
                }
            }
            if (wake) {
                wake();
            }
        }

       private:
        std::atomic<std::int64_t> mNowMs;
        std::mutex mMutex;
        std::condition_variable mCv;
        std::optional<types::Timestamp> mParkedUntil;
        std::function<void()> mWake;
    };

    // A source whose stepped clock starts at `start`, and that waits `delay`
    // (50 ms), then `retry` (20 ms), for at most `patience`.
    SchwabDataSource DailySource(types::Timestamp start,
                                 std::chrono::milliseconds patience = 2s) {
        mClock = std::make_shared<SteppedClock>(start);
        SchwabDataSource::Options options;
        options.base_url = "https://api.test/marketdata/v1";
        options.clock = [clock = mClock] { return clock->Now(); };
        options.daily_bar_delay = 50ms;
        options.daily_bar_retry = 20ms;
        options.daily_bar_patience = patience;
        options.daily_bar_park = [clock = mClock](types::Timestamp until,
                                                  std::function<void()> wake) {
            clock->Park(until, std::move(wake));
        };
        return SchwabDataSource(
            std::make_shared<SchwabApi>(mAuth, mHttp,
                                        SchwabApi::Options{1000, 1000}),
            std::move(options));
    }

    // Waits for the poller to park, steps the clock to that deadline, and
    // waits for the poller to finish that wake and park at the next one.
    std::optional<types::Timestamp> StepWake() {
        const auto wake_at = mClock->WaitUntilParked();
        if (!wake_at) {
            return std::nullopt;
        }
        mClock->AdvanceTo(*wake_at);
        if (!mClock->WaitUntilParked()) {
            return std::nullopt;
        }
        return wake_at;
    }

    // Price history answers with `candles` (the calendar's /markets gets a
    // 404, so it keeps to its rules).
    void ReplyDaily(std::function<std::vector<std::string>()> candles) {
        mHttp->reply = [candles =
                            std::move(candles)](const net::HttpRequest& r) {
            if (!r.url.ends_with("/pricehistory")) {
                return Status(404);
            }
            return types::Result<net::HttpResponse>(
                net::HttpResponse{200, Candles(candles()), {}});
        };
    }

    std::shared_ptr<SteppedClock> mClock;
    std::mutex mBarsMutex;
    std::vector<std::pair<types::Symbol, types::Bar>> mBars;
    BarCallback Collect() {
        return [this](const types::Symbol& symbol, Timeframe tf,
                      const types::Bar& bar) {
            EXPECT_EQ(tf, Timeframe::kD1);
            std::lock_guard lock(mBarsMutex);
            mBars.emplace_back(symbol, bar);
        };
    }
    std::size_t BarCount() {
        std::lock_guard lock(mBarsMutex);
        return mBars.size();
    }
};

TEST_F(SchwabDailyBarsTest, ADaysBarIsFetchedOnceTheDayHasEnded) {
    // Schwab dates a daily candle at midnight in Chicago, 06:00 UTC.
    ReplyDaily([] {
        return std::vector{Candle("2026-11-04T06:00:00Z", "101"),
                           Candle("2026-11-05T06:00:00Z", "102")};
    });
    // Thursday, just before the day ends.
    auto source = DailySource(At("2026-11-05T23:59:59.900Z"));
    auto sub = source.StreamBars({"brk.b"}, Timeframe::kD1, Collect());
    ASSERT_OK(sub);
    ASSERT_EQ(mClock->WaitUntilParked(), At("2026-11-06T00:00:00.050Z"));
    EXPECT_TRUE(mHttp->To("/pricehistory").empty());
    ASSERT_EQ(StepWake(), At("2026-11-06T00:00:00.050Z"));
    EXPECT_EQ(mClock->WaitUntilParked(), At("2026-11-07T00:00:00.050Z"));
    sub->reset();
    mClock->AdvanceTo(At("2026-11-07T00:00:00.050Z"));

    // Wednesday's bar closed before the subscription: only Thursday's.
    ASSERT_EQ(mBars.size(), 1u);
    EXPECT_EQ(mBars[0].first, "BRK.B");
    EXPECT_EQ(mBars[0].second.open_time, At("2026-11-05T00:00:00Z"));
    EXPECT_EQ(mBars[0].second.close, types::Decimal::FromInt(102));
    const auto asked = mHttp->To("/pricehistory");
    ASSERT_EQ(asked.size(), 1u);
    EXPECT_EQ(asked[0].query.at("symbol"), "BRK/B");
    EXPECT_EQ(asked[0].query.at("frequencyType"), "daily");
}

// A callback that throws (it must not) is logged, and the poller's thread
// carries on rather than ending the process: the next symbol's bar still
// arrives.
TEST_F(SchwabDailyBarsTest, ACallbackThatThrowsDoesNotStopThePoller) {
    ReplyDaily([] {
        return std::vector{Candle("2026-11-04T06:00:00Z", "101"),
                           Candle("2026-11-05T06:00:00Z", "102")};
    });
    auto source = DailySource(At("2026-11-05T23:59:59.900Z"));
    auto collect = Collect();
    auto sub =
        source.StreamBars({"SPY", "XLF"}, Timeframe::kD1,
                          [collect](const types::Symbol& symbol, Timeframe tf,
                                    const types::Bar& bar) {
                              if (symbol == "SPY") {
                                  throw 42;  // not even a std::exception
                              }
                              collect(symbol, tf, bar);
                          });
    ASSERT_OK(sub);
    ASSERT_EQ(StepWake(), At("2026-11-06T00:00:00.050Z"));
    EXPECT_EQ(mClock->WaitUntilParked(), At("2026-11-07T00:00:00.050Z"));
    (*sub)->Stop();
    ASSERT_EQ(mBars.size(), 1u);
    EXPECT_EQ(mBars[0].first, "XLF");
}

TEST_F(SchwabDailyBarsTest, ALateBarIsAskedForAgainUntilItComes) {
    std::atomic<int> answers{0};
    ReplyDaily([&answers] {
        // Thursday's candle is there from the third answer.
        std::vector<std::string> candles{Candle("2026-11-04T06:00:00Z")};
        if (++answers >= 3) {
            candles.push_back(Candle("2026-11-05T06:00:00Z"));
        }
        return candles;
    });
    auto source = DailySource(At("2026-11-05T23:59:59.900Z"));
    auto sub = source.StreamBars({"SPY", "XLF"}, Timeframe::kD1, Collect());
    ASSERT_OK(sub);
    ASSERT_EQ(StepWake(), At("2026-11-06T00:00:00.050Z"));
    EXPECT_EQ(mHttp->To("/pricehistory").size(), 2u);
    EXPECT_EQ(BarCount(), 0u);
    ASSERT_EQ(StepWake(), At("2026-11-06T00:00:00.070Z"));
    EXPECT_EQ(mClock->WaitUntilParked(), At("2026-11-07T00:00:00.050Z"));
    (*sub)->Stop();

    // Each symbol was asked twice (the answers count across both), and
    // nothing more once both had come.
    EXPECT_EQ(mHttp->To("/pricehistory").size(), 4u);
    ASSERT_EQ(mBars.size(), 2u);
    for (const auto& [symbol, bar] : mBars) {
        EXPECT_EQ(bar.open_time, At("2026-11-05T00:00:00Z")) << symbol;
    }
}

TEST_F(SchwabDailyBarsTest, AMissingBarIsGivenUpOnAfterThePatience) {
    std::atomic<bool> backfilled{false};
    ReplyDaily([&backfilled] {
        if (backfilled.load()) {
            return std::vector{Candle("2026-11-04T06:00:00Z", "101"),
                               Candle("2026-11-05T06:00:00Z", "102"),
                               Candle("2026-11-06T06:00:00Z", "103")};
        }
        return std::vector{Candle("2026-11-04T06:00:00Z", "101")};
    });
    auto source = DailySource(At("2026-11-05T23:59:59.900Z"), 100ms);
    auto sub = source.StreamBars({"SPY"}, Timeframe::kD1, Collect());
    ASSERT_OK(sub);
    // Tries at +50 ms, +70 ms and +90 ms; +110 ms exceeds the 100 ms patience,
    // so the poller gives up for the night and parks until after Friday.
    ASSERT_EQ(StepWake(), At("2026-11-06T00:00:00.050Z"));
    ASSERT_EQ(StepWake(), At("2026-11-06T00:00:00.070Z"));
    ASSERT_EQ(StepWake(), At("2026-11-06T00:00:00.090Z"));
    EXPECT_EQ(mClock->WaitUntilParked(), At("2026-11-07T00:00:00.050Z"));
    EXPECT_EQ(mHttp->To("/pricehistory").size(), 3u);
    EXPECT_EQ(BarCount(), 0u);

    // Advancing through Friday makes no more requests; after Friday ends,
    // both Thursday's missing bar and Friday's bar are fetched together.
    mClock->AdvanceTo(At("2026-11-06T12:00:00Z"));
    EXPECT_EQ(mHttp->To("/pricehistory").size(), 3u);
    backfilled.store(true);
    ASSERT_EQ(StepWake(), At("2026-11-07T00:00:00.050Z"));
    EXPECT_EQ(mClock->WaitUntilParked(), At("2026-11-08T00:00:00.050Z"));
    (*sub)->Stop();

    EXPECT_EQ(mHttp->To("/pricehistory").size(), 4u);
    ASSERT_EQ(mBars.size(), 2u);
    EXPECT_EQ(mBars[0].second.open_time, At("2026-11-05T00:00:00Z"));
    EXPECT_EQ(mBars[0].second.close, types::Decimal::FromInt(102));
    EXPECT_EQ(mBars[1].second.open_time, At("2026-11-06T00:00:00Z"));
    EXPECT_EQ(mBars[1].second.close, types::Decimal::FromInt(103));
}

TEST_F(SchwabDailyBarsTest, ADayWithoutASessionIsNotAskedAbout) {
    ReplyDaily([] { return std::vector{Candle("2026-11-06T06:00:00Z")}; });
    // Saturday.
    auto source = DailySource(At("2026-11-07T23:59:59.900Z"));
    auto sub = source.StreamBars({"SPY"}, Timeframe::kD1, Collect());
    ASSERT_OK(sub);
    ASSERT_EQ(StepWake(), At("2026-11-08T00:00:00.050Z"));
    ASSERT_EQ(StepWake(), At("2026-11-09T00:00:00.050Z"));
    EXPECT_EQ(mClock->WaitUntilParked(), At("2026-11-10T00:00:00.050Z"));
    (*sub)->Stop();
    EXPECT_TRUE(mHttp->To("/pricehistory").empty());
    EXPECT_EQ(BarCount(), 0u);
}

TEST_F(SchwabDailyBarsTest, StopWakesARealTimePoller) {
    std::mutex mutex;
    std::condition_variable cv;
    int clock_reads = 0;
    SchwabDataSource::Options options;
    options.base_url = "https://api.test/marketdata/v1";
    options.clock = [&] {
        {
            std::lock_guard lock(mutex);
            ++clock_reads;
        }
        cv.notify_all();
        return At("2026-11-05T12:00:00Z");
    };
    // Leave daily_bar_park null so SleepUntil uses wait_for over the 12-hour
    // wait until midnight + daily_bar_delay.
    SchwabDataSource source(
        std::make_shared<SchwabApi>(mAuth, mHttp,
                                    SchwabApi::Options{1000, 1000}),
        std::move(options));
    auto sub = source.StreamBars({"SPY"}, Timeframe::kD1, Collect());
    ASSERT_OK(sub);
    {
        std::unique_lock lock(mutex);
        // 1: constructor's yesterday; 2: Work()'s day_end; 3: SleepUntil's
        // now under mGate->mutex right before wait_for.
        ASSERT_TRUE(cv.wait_for(lock, 5s, [&] { return clock_reads >= 3; }));
    }
    (*sub)->Stop();
    EXPECT_TRUE(mHttp->To("/pricehistory").empty());
    EXPECT_EQ(BarCount(), 0u);
}

TEST_F(SchwabDailyBarsTest,
       ParkedWakeIsSafeUnderCallerLockAndAfterDestruction) {
    ReplyDaily([] { return std::vector{Candle("2026-11-05T06:00:00Z")}; });
    std::mutex mutex;
    std::condition_variable cv;
    types::Timestamp now = At("2026-11-05T23:59:59.900Z");
    std::optional<types::Timestamp> parked;
    std::function<void()> wake;

    SchwabDataSource::Options options;
    options.base_url = "https://api.test/marketdata/v1";
    options.daily_bar_delay = 50ms;
    options.clock = [&] {
        std::lock_guard lock(mutex);
        return now;
    };
    options.daily_bar_park = [&](types::Timestamp until,
                                 std::function<void()> w) {
        {
            std::lock_guard lock(mutex);
            parked = until;
            wake = std::move(w);
        }
        cv.notify_all();
    };
    SchwabDataSource source(
        std::make_shared<SchwabApi>(mAuth, mHttp,
                                    SchwabApi::Options{1000, 1000}),
        std::move(options));
    auto sub = source.StreamBars({"SPY"}, Timeframe::kD1, Collect());
    ASSERT_OK(sub);
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, 5s, [&] { return parked.has_value(); }));
        EXPECT_EQ(*parked, At("2026-11-06T00:00:00.050Z"));
        // Calling wake() while holding the same mutex that clock() acquires
        // exercises Gate::mutex's leaf-lock invariant.
        now = *parked;
        parked.reset();
        wake();
        ASSERT_TRUE(cv.wait_for(lock, 5s, [&] { return parked.has_value(); }));
        EXPECT_EQ(*parked, At("2026-11-07T00:00:00.050Z"));
    }
    EXPECT_EQ(BarCount(), 1u);

    // Destroy the subscription while parked, then invoke both SteppedClock's
    // and this test's stale wake callbacks after ~DailyBarPoller().
    sub->reset();
    {
        std::lock_guard lock(mutex);
        now = At("2026-11-07T00:00:00.050Z");
        ASSERT_TRUE(static_cast<bool>(wake));
        wake();
    }
    EXPECT_EQ(mHttp->To("/pricehistory").size(), 1u);
}

TEST_F(SchwabDailyBarsTest, RefusesSymbolsSchwabCannotTake) {
    auto source = DailySource(At("2026-11-05T12:00:00Z"));
    EXPECT_FALSE(source.StreamBars({"BTC/USD"}, Timeframe::kD1, Collect()));
    EXPECT_FALSE(source.StreamBars({}, Timeframe::kD1, Collect()));
    EXPECT_FALSE(source.StreamBars({"SPY"}, Timeframe::kD1, nullptr));
}

}  // namespace
}  // namespace kestrel::data
