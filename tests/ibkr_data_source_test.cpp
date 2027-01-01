#include "kestrel/data/ibkr_data_source.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include "ibkr_fake_gateway.hpp"
#include "kestrel/data/ibkr_session.hpp"

namespace kestrel::data {
namespace {

using ibkr::testing::FakeGateway;
using types::Decimal;
using types::Timestamp;
using namespace std::chrono_literals;

constexpr std::int64_t kT0 = 1'766'068'200;  // 2025-12-18 14:30:00 UTC
constexpr std::int64_t kDay = 86'400;
constexpr std::int64_t kHour = 3'600;
constexpr std::int64_t kBar = 300;  // 5 minutes

Timestamp At(std::int64_t seconds) {
    return Timestamp(std::chrono::seconds(seconds));
}

ibkr::Session::Options SessionOptions(const FakeGateway& gw) {
    ibkr::Session::Options o;
    o.host = "127.0.0.1";
    o.port = gw.Port();
    o.client_id = 7;
    o.connect_timeout = 10'000ms;
    return o;
}

ibkr::ContractData NqContract(std::int32_t req_id, std::int32_t con_id,
                              const std::string& last_trade,
                              std::string local) {
    ibkr::ContractData d;
    d.req_id = req_id;
    d.contract.con_id = con_id;
    d.contract.symbol = "NQ";
    d.contract.sec_type = "FUT";
    d.contract.last_trade_date_or_contract_month = last_trade;
    d.contract.last_trade_date = last_trade;
    d.contract.multiplier = 20;
    d.contract.exchange = "CME";
    d.contract.currency = "USD";
    d.contract.local_symbol = std::move(local);
    d.contract.trading_class = "NQ";
    d.details.min_tick = "0.25";
    return d;
}

// Answers contract requests with NQ's March and June 2026 contracts.
void AnswerContracts(FakeGateway& gw, const FakeGateway::Request& r) {
    if (r.id != ibkr::out::kRequestContractData) {
        return;
    }
    auto req = ibkr::request::ContractDataRequest(r.body);
    ASSERT_TRUE(req);
    gw.Reply(ibkr::in::kContractData,
             ibkr::reply::ContractData(
                 NqContract(req->req_id, 202606, "20260618", "NQM6")));
    gw.Reply(ibkr::in::kContractData,
             ibkr::reply::ContractData(
                 NqContract(req->req_id, 202603, "20260320", "NQH6")));
    gw.Reply(ibkr::in::kContractDataEnd, ibkr::reply::ReqIdOnly(req->req_id));
}

ibkr::HistoricalBar RawBar(std::int64_t t, double close,
                           std::string volume = "10") {
    return {std::to_string(t), close - 1, close + 1, close - 2, close,
            std::move(volume), "0", 1};
}

// A clock the test moves by hand.
struct ManualClock {
    std::atomic<std::int64_t> ms{kT0 * 1000};
    Timestamp operator()() const {
        return Timestamp(std::chrono::milliseconds(ms.load()));
    }
    void Set(std::int64_t seconds) { ms = seconds * 1000; }
};

IbkrDataSource::Options SourceOptions(
    const FakeGateway& gw, const std::shared_ptr<ManualClock>& clock) {
    IbkrDataSource::Options o;
    o.session = SessionOptions(gw);
    o.request_timeout = 10'000ms;
    o.history_spacing = 0ms;
    o.history_resend_gap = 0ms;
    o.stream_tick = 10ms;
    o.bar_close_grace = 15'000ms;
    o.reconnect.initial_delay = 20ms;
    o.reconnect.max_delay = 50ms;
    o.clock = [clock] { return (*clock)(); };
    return o;
}

// The same with extended hours, so that bars at any time of day are kept:
// for tests about something other than the session.
IbkrDataSource::Options AllHoursOptions(
    const FakeGateway& gw, const std::shared_ptr<ManualClock>& clock) {
    auto o = SourceOptions(gw, clock);
    o.extended_hours = true;
    return o;
}

// --- Session -----------------------------------------------------------------

TEST(IbkrSession, ConnectsThroughTheHandshakeAndStartsTheApi) {
    FakeGateway gw;
    auto session = ibkr::Session::Connect(SessionOptions(gw));
    ASSERT_TRUE(session) << session.error().ToString();
    EXPECT_TRUE((*session)->Connected());
    EXPECT_EQ((*session)->ServerVersion(), ibkr::kMaxServerVersion);
    EXPECT_EQ((*session)->Accounts(), "DU0000000");
    auto starts = gw.RequestsWithId(ibkr::out::kStartApi);
    ASSERT_EQ(starts.size(), 1U);
    EXPECT_EQ(ibkr::request::StartApiClientId(starts[0].body).value(), 7);
    EXPECT_EQ((*session)->FirstOrderId(), 1);
}

TEST(IbkrSession, RefusesToWaitForARequestOnTheReaderThread) {
    FakeGateway gw;
    auto session = ibkr::Session::Connect(SessionOptions(gw));
    ASSERT_TRUE(session);
    std::atomic<int> category{-1};
    ibkr::Session& s = **session;
    s.Register(99, ibkr::Session::Handlers{
                       .on_message =
                           [&](const ibkr::Message&) {
                               ibkr::Contract query;
                               query.symbol = "NQ";
                               auto r = s.RequestContractDetails(query, 10'000ms);
                               category = static_cast<int>(r.error().category);
                           },
                       .on_error = {},
                       .on_disconnect = {},
                   });
    gw.Reply(ibkr::in::kTickSize,
             ibkr::reply::TickSize({99, ibkr::tick::kBidSize, "1"}));
    ASSERT_TRUE(gw.WaitFor([&] { return category.load() >= 0; }));
    EXPECT_EQ(category.load(), static_cast<int>(types::ErrorCategory::kInternal));
    s.Unregister(99);
}

TEST(IbkrSession, PingsTheGateway) {
    FakeGateway gw;
    std::atomic<bool> answer{true};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        if (r.id == ibkr::out::kRequestCurrentTime && answer) {
            g.Reply(ibkr::in::kCurrentTime, ibkr::reply::CurrentTime(kT0));
        }
    });
    auto session = ibkr::Session::Connect(SessionOptions(gw));
    ASSERT_TRUE(session);
    EXPECT_TRUE((*session)->Ping(10'000ms));
    answer = false;
    auto frozen = (*session)->Ping(200ms);
    ASSERT_FALSE(frozen);
    EXPECT_EQ(frozen.error().category, types::ErrorCategory::kTimeout);
}

TEST(IbkrSession, RefusesAGatewayOlderThanTheProtobufProtocol) {
    FakeGateway gw(178);
    auto session = ibkr::Session::Connect(SessionOptions(gw));
    ASSERT_FALSE(session);
    EXPECT_EQ(session.error().category, types::ErrorCategory::kUnsupported);
    EXPECT_NE(session.error().message.find("10.50.1"), std::string::npos);
}

TEST(IbkrSession, FailsFastWhenNothingListens) {
    // A port held bound but not listening refuses connections, and no other
    // process can take it while the test runs.
    const int held = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(held, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::bind(held, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
              0);
    socklen_t len = sizeof(addr);
    ASSERT_EQ(::getsockname(held, reinterpret_cast<sockaddr*>(&addr), &len),
              0);
    ibkr::Session::Options o;
    o.port = ntohs(addr.sin_port);
    o.connect_timeout = 2'000ms;
    auto session = ibkr::Session::Connect(o);
    ASSERT_FALSE(session);
    EXPECT_EQ(session.error().category, types::ErrorCategory::kNetwork);
    ::close(held);
}

TEST(IbkrSession, ContractDetailsCollectsEveryMatchAndMapsErrors) {
    FakeGateway gw;
    gw.OnRequest(AnswerContracts);
    auto session = ibkr::Session::Connect(SessionOptions(gw));
    ASSERT_TRUE(session);
    ibkr::Contract query;
    query.symbol = "NQ";
    query.sec_type = "FUT";
    query.exchange = "CME";
    auto found = (*session)->RequestContractDetails(query, 10'000ms);
    ASSERT_TRUE(found) << found.error().ToString();
    ASSERT_EQ(found->size(), 2U);
    EXPECT_EQ((*found)[0].contract.local_symbol, "NQM6");

    gw.OnRequest([](FakeGateway& g, const FakeGateway::Request& r) {
        auto req = ibkr::request::ContractDataRequest(r.body);
        g.Reply(ibkr::in::kErrorMessage,
                ibkr::reply::ErrorMessage(
                    {.id = req->req_id,
                     .code = 200,
                     .message = "No security definition has been found"}));
    });
    auto missing = (*session)->RequestContractDetails(query, 10'000ms);
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().category, types::ErrorCategory::kNotFound);
    EXPECT_EQ(missing.error().provider_code, "200");
}

TEST(IbkrSession, HistoricalDataTreatsNoDataAsEmptyAndPacingAsARateLimit) {
    FakeGateway gw;
    std::atomic<int> calls{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        switch (++calls) {
            case 1:
                g.Reply(ibkr::in::kHistoricalData,
                        ibkr::reply::HistoricalData(
                            {req->req_id, {RawBar(kT0, 100), RawBar(kT0 + 300, 101)}}));
                g.Reply(ibkr::in::kHistoricalDataEnd,
                        ibkr::reply::ReqIdOnly(req->req_id));
                break;
            case 2:
                g.Reply(ibkr::in::kErrorMessage,
                        ibkr::reply::ErrorMessage(
                            {.id = req->req_id,
                             .code = 162,
                             .message = "Historical Market Data Service error "
                                        "message:HMDS query returned no data"}));
                break;
            default:
                g.Reply(ibkr::in::kErrorMessage,
                        ibkr::reply::ErrorMessage(
                            {.id = req->req_id,
                             .code = 162,
                             .message = "Historical Market Data Service error "
                                        "message:Historical data request "
                                        "pacing violation"}));
                break;
        }
    });
    auto session = ibkr::Session::Connect(SessionOptions(gw));
    ASSERT_TRUE(session);
    ibkr::HistoricalDataRequest request;
    request.bar_size = "5 mins";
    request.duration = "1 D";
    auto bars = (*session)->RequestHistoricalData(request, 10'000ms);
    ASSERT_TRUE(bars) << bars.error().ToString();
    EXPECT_EQ(bars->size(), 2U);
    auto empty = (*session)->RequestHistoricalData(request, 10'000ms);
    ASSERT_TRUE(empty) << empty.error().ToString();
    EXPECT_TRUE(empty->empty());
    auto paced = (*session)->RequestHistoricalData(request, 10'000ms);
    ASSERT_FALSE(paced);
    EXPECT_EQ(paced.error().category, types::ErrorCategory::kRateLimit);
}

TEST(IbkrSession, ADroppedConnectionFailsThePendingRequest) {
    FakeGateway gw;
    gw.OnRequest([](FakeGateway& g, const FakeGateway::Request& r) {
        if (r.id == ibkr::out::kRequestHistoricalData) {
            g.DropConnection();
        }
    });
    auto session = ibkr::Session::Connect(SessionOptions(gw));
    ASSERT_TRUE(session);
    ibkr::HistoricalDataRequest request;
    auto bars = (*session)->RequestHistoricalData(request, 10'000ms);
    ASSERT_FALSE(bars);
    EXPECT_EQ(bars.error().category, types::ErrorCategory::kNetwork);
    EXPECT_FALSE((*session)->Connected());
}

// --- Pure helpers ----------------------------------------------------------

TEST(IbkrHelpers, PicksTheSoonestContractOutsideItsRollWindow) {
    using std::chrono::year;
    using std::chrono::December;
    using std::chrono::March;
    std::vector<ibkr::ContractData> candidates = {
        NqContract(1, 3, "20260618", "NQM6"),
        NqContract(1, 2, "20260320", "NQH6"),
        NqContract(1, 1, "20251219", "NQZ5"),
    };
    // Dec 1: December has 18 days left, beyond the 8-day window.
    EXPECT_EQ(ibkr::PickFrontContract(candidates,
                                      year(2025) / December / 1, 8)
                  .value(),
              2U);
    // Dec 11: December is 8 days out, so March takes over.
    EXPECT_EQ(ibkr::PickFrontContract(candidates,
                                      year(2025) / December / 11, 8)
                  .value(),
              1U);
    // Past every expiry but June's window.
    EXPECT_FALSE(ibkr::PickFrontContract(candidates, year(2026) / 6 / 12, 8));
    EXPECT_EQ(ibkr::PickFrontContract(candidates, year(2026) / March / 1, 8)
                  .value(),
              1U);
}

TEST(IbkrHelpers, ConvertsBarsKeepingPricesExact) {
    auto bar = ibkr::ToBar({"1766068200", 21345.25, 21350.5, 21340, 21349.75,
                            "1234", "21346.1", 99});
    ASSERT_TRUE(bar) << bar.error().ToString();
    EXPECT_EQ(bar->open_time, At(kT0));
    EXPECT_EQ(bar->open, Decimal::Parse("21345.25").value());
    EXPECT_EQ(bar->high, Decimal::Parse("21350.5").value());
    EXPECT_EQ(bar->low, Decimal::FromInt(21340));
    EXPECT_EQ(bar->close, Decimal::Parse("21349.75").value());
    EXPECT_EQ(bar->volume, Decimal::FromInt(1234));
    EXPECT_FALSE(ibkr::ToBar({"20251218", 1, 1, 1, 1, "1", "1", 1}));
    EXPECT_EQ(ibkr::ToBar({"1766068200", 1, 1, 1, 1, "-1", "", 0})->volume,
              Decimal());
}

TEST(IbkrHelpers, MapsIntradayTimeframesOnly) {
    EXPECT_EQ(ibkr::BarSize(types::Timeframe::kM5).value(), "5 mins");
    EXPECT_EQ(ibkr::BarSize(types::Timeframe::kM1).value(), "1 min");
    EXPECT_EQ(ibkr::BarSize(types::Timeframe::kH1).value(), "1 hour");
    EXPECT_FALSE(ibkr::BarSize(types::Timeframe::kD1));
}

// --- Data source -------------------------------------------------------------

TEST(IbkrDataSource, ResolvesTheFrontContractOnceForSymbolInfo) {
    FakeGateway gw;
    gw.OnRequest(AnswerContracts);
    auto clock = std::make_shared<ManualClock>();
    clock->Set(1'766'016'000);  // 2025-12-18: March 2026 is the front
    IbkrDataSource source(SourceOptions(gw, clock));
    auto info = source.GetSymbolInfo("nq");
    ASSERT_TRUE(info) << info.error().ToString();
    EXPECT_EQ(info->symbol, "NQ");
    EXPECT_EQ(info->tick_size, Decimal(25, 2));
    EXPECT_EQ(info->lot_size, Decimal::FromInt(1));
    auto again = source.Resolve("NQ");
    ASSERT_TRUE(again);
    EXPECT_EQ(again->contract.local_symbol, "NQH6");
    EXPECT_EQ(again->contract.con_id, 202603);
    EXPECT_EQ(gw.RequestsWithId(ibkr::out::kRequestContractData).size(), 1U);
    EXPECT_FALSE(source.GetSymbolInfo("BTC/USD"));
}

TEST(IbkrDataSource, GetBarsPagesBackwardsAndDropsTheFormingBar) {
    FakeGateway gw;
    // Bars every 5 minutes from kT0 - 10 days to kT0 + 1 h; each request gets
    // the bars ending at its end time within its duration.
    gw.OnRequest([](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        std::tm tm{};
        strptime(req->end_date_time.c_str(), "%Y%m%d-%H:%M:%S", &tm);
        const std::int64_t end = timegm(&tm);
        const std::int64_t days = std::stoll(req->duration);
        ibkr::HistoricalData data{req->req_id, {}};
        const std::int64_t from = (end - days * kDay + 299) / 300 * 300;
        for (std::int64_t t = from; t < end; t += 300) {
            if (t >= kT0 - 10 * kDay && t <= kT0 + 3'600) {
                data.bars.push_back(
                    RawBar(t, 100.0 + static_cast<double>(t - kT0) / 300.0));
            }
        }
        g.Reply(ibkr::in::kHistoricalData, ibkr::reply::HistoricalData(data));
        g.Reply(ibkr::in::kHistoricalDataEnd, ibkr::reply::ReqIdOnly(req->req_id));
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 3'600 + 120);  // the kT0 + 1 h bar is still forming
    IbkrDataSource source(AllHoursOptions(gw, clock));
    auto bars = source.GetBars("NQ", types::Timeframe::kM5,
                               At(kT0 - 40 * kDay), At(kT0 + kDay));
    ASSERT_TRUE(bars) << bars.error().ToString();
    ASSERT_FALSE(bars->empty());
    EXPECT_EQ(bars->front().open_time, At(kT0 - 10 * kDay));
    EXPECT_EQ(bars->back().open_time, At(kT0 + 3'300));
    EXPECT_EQ(bars->size(), static_cast<std::size_t>(10 * 288 + 12));
    for (std::size_t i = 1; i < bars->size(); ++i) {
        ASSERT_EQ((*bars)[i].open_time - (*bars)[i - 1].open_time, 300s);
    }
    const auto requests = gw.RequestsWithId(ibkr::out::kRequestHistoricalData);
    ASSERT_GE(requests.size(), 2U);  // more than one page
    auto first = ibkr::request::HistoricalDataRequest(requests[0].body);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->contract.con_id, 202603);
    EXPECT_EQ(first->contract.exchange, "CME");
    EXPECT_EQ(first->bar_size, "5 mins");
    EXPECT_FALSE(first->use_rth);  // extended hours
    EXPECT_FALSE(first->keep_up_to_date);
    EXPECT_EQ(first->format_date, 2);
    EXPECT_EQ(first->end_date_time, "20251218-15:32:00");  // now, not the end

    // A range inside one page is one request, cut to the range.
    auto inside = source.GetBars("NQ", types::Timeframe::kM5, At(kT0),
                                 At(kT0 + 1'800));
    ASSERT_TRUE(inside);
    ASSERT_EQ(inside->size(), 6U);
    EXPECT_EQ(inside->front().open_time, At(kT0));
}

TEST(IbkrDataSource, GetBarsPagesPastAClosedMarketLongerThanAPage) {
    // 1-minute bars (3-day pages) from kT0 - 12 days to kT0, with nothing
    // from kT0 - 8 days to kT0 - 3 days: longer than a page.
    FakeGateway gw;
    gw.OnRequest([](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        std::tm tm{};
        strptime(req->end_date_time.c_str(), "%Y%m%d-%H:%M:%S", &tm);
        const std::int64_t end = timegm(&tm);
        const std::int64_t days = std::stoll(req->duration);
        ibkr::HistoricalData data{req->req_id, {}};
        for (std::int64_t t = (end - days * kDay + 59) / 60 * 60; t < end;
             t += 60) {
            const bool gap = t >= kT0 - 8 * kDay && t < kT0 - 3 * kDay;
            if (t >= kT0 - 12 * kDay && t < kT0 && !gap) {
                data.bars.push_back(RawBar(t, 100));
            }
        }
        g.Reply(ibkr::in::kHistoricalData, ibkr::reply::HistoricalData(data));
        g.Reply(ibkr::in::kHistoricalDataEnd, ibkr::reply::ReqIdOnly(req->req_id));
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 120);
    IbkrDataSource source(AllHoursOptions(gw, clock));
    auto bars = source.GetBars("NQ", types::Timeframe::kM1,
                               At(kT0 - 12 * kDay), At(kT0));
    ASSERT_TRUE(bars) << bars.error().ToString();
    ASSERT_EQ(bars->size(), static_cast<std::size_t>((4 + 3) * 1'440));
    EXPECT_EQ(bars->front().open_time, At(kT0 - 12 * kDay));
    EXPECT_EQ(bars->back().open_time, At(kT0 - 60));
}

// IBKR's regular hours for CME futures run 09:30 to 17:00 New York, and past
// an early close; the bars kept are those of Hours()' 09:30-16:00 session.
TEST(IbkrDataSource, GetBarsKeepsTheRegularSessionOnly) {
    // 5-minute bars from 09:30 to 17:00 New York (14:30-22:00 UTC in
    // December) on Tuesday Dec 23 2025 and on Christmas Eve, which closes
    // at 13:00.
    const std::int64_t dec23 = kT0 + 5 * kDay;  // 14:30 UTC
    const std::int64_t dec24 = kT0 + 6 * kDay;
    FakeGateway gw;
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        std::tm tm{};
        strptime(req->end_date_time.c_str(), "%Y%m%d-%H:%M:%S", &tm);
        const std::int64_t end = timegm(&tm);
        const std::int64_t days = std::stoll(req->duration);
        ibkr::HistoricalData data{req->req_id, {}};
        for (const std::int64_t day : {dec23, dec24}) {
            for (std::int64_t t = day; t < day + 90 * kBar; t += 300) {
                if (t >= end - days * kDay && t < end) {
                    data.bars.push_back(RawBar(t, 100));
                }
            }
        }
        g.Reply(ibkr::in::kHistoricalData, ibkr::reply::HistoricalData(data));
        g.Reply(ibkr::in::kHistoricalDataEnd,
                ibkr::reply::ReqIdOnly(req->req_id));
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 7 * kDay);
    const auto fetch = [&](const IbkrDataSource::Options& options) {
        IbkrDataSource source(options);
        auto bars = source.GetBars("NQ", types::Timeframe::kM5,
                                   At(dec23 - 3'600), At(kT0 + 7 * kDay));
        EXPECT_TRUE(bars) << bars.error().ToString();
        return bars.value_or(std::vector<types::Bar>{});
    };
    const auto regular = fetch(SourceOptions(gw, clock));
    auto first = ibkr::request::HistoricalDataRequest(
        gw.RequestsWithId(ibkr::out::kRequestHistoricalData).at(0).body);
    ASSERT_TRUE(first);
    EXPECT_TRUE(first->use_rth);
    const auto on = [&](std::int64_t day) {
        std::vector<Timestamp> opens;
        for (const auto& bar : regular) {
            if (bar.open_time >= At(day) &&
                bar.open_time < At(day + kDay / 2)) {
                opens.push_back(bar.open_time);
            }
        }
        return opens;
    };
    // 09:30 to the 15:55 bar: 78 bars.
    const auto tuesday = on(dec23);
    ASSERT_EQ(tuesday.size(), 78U);
    EXPECT_EQ(tuesday.front(), At(dec23));
    EXPECT_EQ(tuesday.back(), At(dec23 + 6 * kHour + 1'500));
    // 09:30 to the 12:55 bar: 42 bars.
    const auto christmas_eve = on(dec24);
    ASSERT_EQ(christmas_eve.size(), 42U);
    EXPECT_EQ(christmas_eve.back(), At(dec24 + 3 * kHour + 1'500));
    EXPECT_EQ(regular.size(), 78U + 42U);

    // With extended hours, every bar is kept.
    EXPECT_EQ(fetch(AllHoursOptions(gw, clock)).size(), 2U * 90U);
}

TEST(IbkrDataSource, GetBarsPagesPastPagesWhoseBarsAreAllDropped) {
    // 1-minute bars (3-day pages): the regular session on Nov 18-21 2025,
    // then only bars of 16:00-17:00 New York for four weeks, more than four
    // pages in a row with no bar kept. They still move the fetch back.
    const std::int64_t first_day = kT0 - 30 * kDay;  // Tue Nov 18, 14:30 UTC
    FakeGateway gw;
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        std::tm tm{};
        strptime(req->end_date_time.c_str(), "%Y%m%d-%H:%M:%S", &tm);
        const std::int64_t end = timegm(&tm);
        const std::int64_t days = std::stoll(req->duration);
        ibkr::HistoricalData data{req->req_id, {}};
        for (std::int64_t day = first_day; day < kT0; day += kDay) {
            const bool session = day < first_day + 4 * kDay;
            const std::int64_t from = session ? day : day + 6 * kHour + 1'800;
            const std::int64_t to =
                session ? day + 6 * kHour + 1'800 : day + 7 * kHour + 1'800;
            for (std::int64_t t = from; t < to; t += 60) {
                if (t >= end - days * kDay && t < end) {
                    data.bars.push_back(RawBar(t, 100));
                }
            }
        }
        g.Reply(ibkr::in::kHistoricalData, ibkr::reply::HistoricalData(data));
        g.Reply(ibkr::in::kHistoricalDataEnd,
                ibkr::reply::ReqIdOnly(req->req_id));
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0);
    IbkrDataSource source(SourceOptions(gw, clock));
    auto bars =
        source.GetBars("NQ", types::Timeframe::kM1, At(first_day), At(kT0));
    ASSERT_TRUE(bars) << bars.error().ToString();
    ASSERT_EQ(bars->size(), 4U * 390U);
    EXPECT_EQ(bars->front().open_time, At(first_day));
    EXPECT_EQ(bars->back().open_time,
              At(first_day + 3 * kDay + 6 * kHour + 1'740));
}

TEST(IbkrDataSource, AStreamDeliversNoBarsAfterTheRegularSession) {
    // The last bar of the session opens at 15:55 New York (20:55 UTC).
    const std::int64_t last = kT0 + 6 * kHour + 1'500;
    FakeGateway gw;
    std::atomic<std::int32_t> stream_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        EXPECT_TRUE(req->use_rth);
        g.Reply(
            ibkr::in::kHistoricalData,
            ibkr::reply::HistoricalData(
                {req->req_id, {RawBar(last - 300, 99), RawBar(last, 100)}}));
        g.Reply(ibkr::in::kHistoricalDataEnd,
                ibkr::reply::ReqIdOnly(req->req_id));
        stream_id = req->req_id;
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(last + 100);
    IbkrDataSource source(SourceOptions(gw, clock));
    std::mutex mutex;
    std::vector<types::Bar> got;
    auto sub = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [&](const types::Symbol&, types::Timeframe, const types::Bar& bar) {
            std::lock_guard lock(mutex);
            got.push_back(bar);
        });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return stream_id.load() != 0; }));
    auto count = [&] {
        std::lock_guard lock(mutex);
        return got.size();
    };
    auto update = [&](std::int64_t t, double close) {
        gw.Reply(ibkr::in::kHistoricalDataUpdate,
                 ibkr::reply::HistoricalDataUpdate(
                     {stream_id.load(), RawBar(t, close)}));
    };
    update(last + 300, 101);  // 16:00: the 15:55 bar is done
    ASSERT_TRUE(gw.WaitFor([&] { return count() == 1; }));
    update(last + 600, 102);      // 16:05: the 16:00 bar is done, but not kept
    clock->Set(last + 900 + 16);  // and the 16:05 bar closes by the clock
    std::this_thread::sleep_for(100ms);
    std::lock_guard lock(mutex);
    ASSERT_EQ(got.size(), 1U);
    EXPECT_EQ(got[0].open_time, At(last));
}

TEST(IbkrDataSource, StreamBarsDeliversEachBarOnceWhenItCloses) {
    FakeGateway gw;
    std::atomic<std::int32_t> stream_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        EXPECT_TRUE(req->keep_up_to_date);
        EXPECT_EQ(req->end_date_time, "");
        // The initial history ends with the bar that is forming.
        g.Reply(ibkr::in::kHistoricalData,
                ibkr::reply::HistoricalData(
                    {req->req_id, {RawBar(kT0 - 300, 99), RawBar(kT0, 100)}}));
        g.Reply(ibkr::in::kHistoricalDataEnd, ibkr::reply::ReqIdOnly(req->req_id));
        stream_id = req->req_id;  // set once sent: updates follow the history
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 100);
    IbkrDataSource source(AllHoursOptions(gw, clock));
    std::mutex mutex;
    std::vector<types::Bar> got;
    auto sub = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [&](const types::Symbol& symbol, types::Timeframe tf,
            const types::Bar& bar) {
            EXPECT_EQ(symbol, "NQ");
            EXPECT_EQ(tf, types::Timeframe::kM5);
            std::lock_guard lock(mutex);
            got.push_back(bar);
        });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return stream_id.load() != 0; }));
    auto count = [&] {
        std::lock_guard lock(mutex);
        return got.size();
    };
    auto update = [&](std::int64_t t, double close) {
        gw.Reply(ibkr::in::kHistoricalDataUpdate,
                 ibkr::reply::HistoricalDataUpdate(
                     {stream_id.load(), RawBar(t, close)}));
    };
    update(kT0, 100.25);   // the forming bar changes
    update(kT0, 100.5);
    update(kT0 + 300, 101);  // the next bar begins: kT0's bar is done
    ASSERT_TRUE(gw.WaitFor([&] { return count() == 1; }));
    {
        std::lock_guard lock(mutex);
        EXPECT_EQ(got[0].open_time, At(kT0));
        EXPECT_EQ(got[0].close, Decimal::Parse("100.5").value());
    }
    update(kT0, 999);  // a late update to a delivered bar is ignored

    // No update after kT0 + 600: the clock closes the bar after the grace.
    clock->Set(kT0 + 600 + 10);
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(count(), 1U);
    clock->Set(kT0 + 600 + 16);
    ASSERT_TRUE(gw.WaitFor([&] { return count() == 2; }));
    {
        std::lock_guard lock(mutex);
        EXPECT_EQ(got[1].open_time, At(kT0 + 300));
        EXPECT_EQ(got[1].close, Decimal::FromInt(101));
    }
    (*sub)->Stop();
    ASSERT_TRUE(gw.WaitFor([&] {
        return !gw.RequestsWithId(ibkr::out::kCancelHistoricalData).empty();
    }));
    EXPECT_EQ(count(), 2U);
}

TEST(IbkrDataSource, StreamsReconnectAndResubscribeAfterTheGatewayDrops) {
    FakeGateway gw;
    std::atomic<std::int32_t> stream_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id == ibkr::out::kRequestHistoricalData) {
            stream_id = ibkr::request::HistoricalDataRequest(r.body)->req_id;
        }
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 100);
    IbkrDataSource source(SourceOptions(gw, clock));
    std::atomic<int> bars{0};
    auto sub = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [&](const types::Symbol&, types::Timeframe, const types::Bar&) {
            ++bars;
        });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] {
        return gw.RequestsWithId(ibkr::out::kRequestHistoricalData).size() == 1;
    }));
    gw.DropConnection();
    ASSERT_TRUE(gw.WaitFor([&] {
        return gw.RequestsWithId(ibkr::out::kRequestHistoricalData).size() == 2;
    }));
    EXPECT_EQ(gw.Connections(), 2);
    ASSERT_TRUE(gw.WaitFor([&] { return (*sub)->ReconnectCount() == 1; }));
    // The resubscribed stream works.
    gw.Reply(ibkr::in::kHistoricalDataUpdate,
             ibkr::reply::HistoricalDataUpdate({stream_id.load(), RawBar(kT0, 1)}));
    gw.Reply(ibkr::in::kHistoricalDataUpdate,
             ibkr::reply::HistoricalDataUpdate(
                 {stream_id.load(), RawBar(kT0 + 300, 2)}));
    ASSERT_TRUE(gw.WaitFor([&] { return bars.load() == 1; }));
    (*sub)->Stop();
}

TEST(IbkrDataSource, StreamsResubscribeWhenTheGatewayLosesTheirData) {
    FakeGateway gw;
    gw.OnRequest(AnswerContracts);
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 100);
    IbkrDataSource source(SourceOptions(gw, clock));
    auto sub = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [](const types::Symbol&, types::Timeframe, const types::Bar&) {});
    ASSERT_TRUE(sub);
    auto requests = [&] {
        return gw.RequestsWithId(ibkr::out::kRequestHistoricalData).size();
    };
    ASSERT_TRUE(gw.WaitFor([&] { return requests() == 1; }));
    // Data kept (1102): asked for again too, for what closed meanwhile.
    gw.Reply(ibkr::in::kErrorMessage,
             ibkr::reply::ErrorMessage(
                 {.id = -1, .code = 1102, .message = "restored, data kept"}));
    ASSERT_TRUE(gw.WaitFor([&] { return requests() == 2; }));
    ASSERT_TRUE(gw.WaitFor([&] { return (*sub)->ReconnectCount() == 1; }));
    // Data lost (1101): the stream asks again on the same connection.
    gw.Reply(ibkr::in::kErrorMessage,
             ibkr::reply::ErrorMessage(
                 {.id = -1, .code = 1101, .message = "restored, data lost"}));
    ASSERT_TRUE(gw.WaitFor([&] { return requests() == 3; }));
    EXPECT_EQ(gw.Connections(), 1);
    ASSERT_TRUE(gw.WaitFor([&] { return (*sub)->ReconnectCount() == 2; }));
    (*sub)->Stop();
}

TEST(IbkrDataSource, AStreamSubscribesNothingUntilEverySymbolResolves) {
    FakeGateway gw;
    gw.OnRequest([](FakeGateway& g, const FakeGateway::Request& r) {
        if (r.id != ibkr::out::kRequestContractData) {
            return;
        }
        auto req = ibkr::request::ContractDataRequest(r.body);
        ASSERT_TRUE(req);
        if (req->contract.symbol == "NQ") {
            AnswerContracts(g, r);
        } else {  // no such contract
            g.Reply(ibkr::in::kContractDataEnd,
                    ibkr::reply::ReqIdOnly(req->req_id));
        }
    });
    auto clock = std::make_shared<ManualClock>();
    IbkrDataSource source(SourceOptions(gw, clock));
    auto sub = source.StreamQuotes({"NQ", "XX"}, [](const types::Quote&) {});
    ASSERT_TRUE(sub);
    // Retried with backoff, and never a market data request for NQ alone.
    ASSERT_TRUE(gw.WaitFor([&] {
        return gw.RequestsWithId(ibkr::out::kRequestContractData).size() >= 4;
    }));
    (*sub)->Stop();
    EXPECT_TRUE(gw.RequestsWithId(ibkr::out::kRequestMarketData).empty());
}

TEST(IbkrDataSource, AStreamSubscribesAgainWhenTheGatewayEndsItsRequest) {
    FakeGateway gw;
    gw.OnRequest(AnswerContracts);
    auto clock = std::make_shared<ManualClock>();
    IbkrDataSource source(SourceOptions(gw, clock));
    auto sub = source.StreamQuotes({"NQ"}, [](const types::Quote&) {});
    ASSERT_TRUE(sub);
    auto requests = [&] {
        return gw.RequestsWithId(ibkr::out::kRequestMarketData);
    };
    ASSERT_TRUE(gw.WaitFor([&] { return requests().size() == 1; }));
    const auto first = ibkr::request::MarketDataRequest(requests()[0].body);
    ASSERT_TRUE(first);
    gw.Reply(ibkr::in::kErrorMessage,
             ibkr::reply::ErrorMessage({.id = first->req_id,
                                        .code = 10197,
                                        .message = "competing live session"}));
    ASSERT_TRUE(gw.WaitFor([&] { return requests().size() == 2; }));
    EXPECT_EQ(gw.Connections(), 1);
    // The ended request was cancelled; the new one has its own id.
    ASSERT_TRUE(gw.WaitFor([&] {
        for (const auto& r : gw.RequestsWithId(ibkr::out::kCancelMarketData)) {
            auto id = ibkr::DecodeReqIdOnly(r.body);
            if (id && *id == first->req_id) {
                return true;
            }
        }
        return false;
    }));
    const auto second = ibkr::request::MarketDataRequest(requests()[1].body);
    ASSERT_TRUE(second);
    EXPECT_NE(second->req_id, first->req_id);
    (*sub)->Stop();
}

TEST(IbkrDataSource, AStreamMovesToTheNextContractAtTheRoll) {
    FakeGateway gw;
    gw.OnRequest(AnswerContracts);
    auto clock = std::make_shared<ManualClock>();
    IbkrDataSource source(SourceOptions(gw, clock));
    auto sub = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [](const types::Symbol&, types::Timeframe, const types::Bar&) {});
    ASSERT_TRUE(sub);
    auto requests = [&] {
        return gw.RequestsWithId(ibkr::out::kRequestHistoricalData);
    };
    ASSERT_TRUE(gw.WaitFor([&] { return requests().size() == 1; }));
    auto first = ibkr::request::HistoricalDataRequest(requests()[0].body);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->contract.con_id, 202603);
    // 2026-03-13: inside 8 days of NQH6's last trade on 2026-03-20.
    clock->Set(1'773'403'200);
    ASSERT_TRUE(gw.WaitFor([&] { return requests().size() == 2; }));
    auto second = ibkr::request::HistoricalDataRequest(requests()[1].body);
    ASSERT_TRUE(second);
    EXPECT_EQ(second->contract.con_id, 202606);
    EXPECT_FALSE(gw.RequestsWithId(ibkr::out::kCancelHistoricalData).empty());
    EXPECT_EQ((*sub)->ReconnectCount(), 0U);  // a roll is not a reconnect
    (*sub)->Stop();
}

TEST(IbkrDataSource, StreamQuotesMergesTicksIntoQuotes) {
    FakeGateway gw;
    std::atomic<std::int32_t> quote_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id == ibkr::out::kRequestMarketData) {
            auto req = ibkr::request::MarketDataRequest(r.body);
            ASSERT_TRUE(req);
            EXPECT_EQ(req->contract.con_id, 202603);
            // The gateway checks the request against the security type.
            EXPECT_EQ(req->contract.sec_type, "FUT");
            EXPECT_EQ(req->contract.local_symbol, "NQH6");
            EXPECT_EQ(req->contract.exchange, "CME");
            EXPECT_FALSE(req->snapshot);
            quote_id = req->req_id;
        }
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0);
    auto options = SourceOptions(gw, clock);
    options.market_data_type = ibkr::MarketDataType::kDelayed;
    IbkrDataSource source(options);
    std::mutex mutex;
    std::vector<types::Quote> got;
    auto sub = source.StreamQuotes({"NQ"}, [&](const types::Quote& q) {
        std::lock_guard lock(mutex);
        got.push_back(q);
    });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return quote_id.load() != 0; }));
    const auto types = gw.RequestsWithId(ibkr::out::kRequestMarketDataType);
    ASSERT_EQ(types.size(), 1U);
    EXPECT_EQ(ibkr::request::MarketDataType(types[0].body).value(), 3);

    const auto id = quote_id.load();
    namespace tick = ibkr::tick;
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kDelayedBid, 21000.25, "4"}));
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kDelayedAsk, 21000.5, ""}));
    gw.Reply(ibkr::in::kTickSize,
             ibkr::reply::TickSize({id, tick::kDelayedAskSize, "6"}));
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kDelayedLast, -1, ""}));  // none
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kDelayedLast, 21000.5, "2"}));
    gw.Reply(ibkr::in::kTickString,
             ibkr::reply::TickString(
                 {id, tick::kDelayedLastTimestamp, std::to_string(kT0 - 600)}));
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return got.size() == 5;
    }));
    std::lock_guard lock(mutex);
    const auto& q = got.back();
    EXPECT_EQ(q.symbol, "NQ");
    EXPECT_EQ(q.venue, "ibkr");
    EXPECT_EQ(q.bid, Decimal::Parse("21000.25").value());
    EXPECT_EQ(q.bid_size, Decimal::FromInt(4));
    EXPECT_EQ(q.ask, Decimal::Parse("21000.5").value());
    EXPECT_EQ(q.ask_size, Decimal::FromInt(6));
    EXPECT_EQ(q.last, Decimal::Parse("21000.5").value());
    EXPECT_EQ(q.last_size, Decimal::FromInt(2));
    EXPECT_EQ(q.exchange_time, At(kT0 - 600));
    EXPECT_EQ(q.received_time, At(kT0));
    EXPECT_FALSE(got[0].ask);  // the first quote had only the bid
}

TEST(IbkrDataSource, DelayedDataFetchesBarsButDoesNotStreamThem) {
    FakeGateway gw;
    gw.OnRequest([](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        g.Reply(ibkr::in::kHistoricalData,
                ibkr::reply::HistoricalData(
                    {req->req_id, {RawBar(kT0 - 600, 1), RawBar(kT0 - 300, 2)}}));
        g.Reply(ibkr::in::kHistoricalDataEnd, ibkr::reply::ReqIdOnly(req->req_id));
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0);
    auto options = AllHoursOptions(gw, clock);
    options.market_data_type = ibkr::MarketDataType::kDelayed;
    IbkrDataSource source(options);
    auto stream = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [](const types::Symbol&, types::Timeframe, const types::Bar&) {});
    ASSERT_FALSE(stream);
    EXPECT_EQ(stream.error().category, types::ErrorCategory::kUnsupported);
    EXPECT_TRUE(gw.RequestsWithId(ibkr::out::kRequestHistoricalData).empty());
    // Fetched bars come (IBKR serves them some 15 minutes late), less the
    // newest, which the delayed data's edge may cut short.
    auto bars = source.GetBars("NQ", types::Timeframe::kM5, At(kT0 - 600),
                               At(kT0));
    ASSERT_TRUE(bars) << bars.error().ToString();
    ASSERT_EQ(bars->size(), 1U);
    EXPECT_EQ(bars->back().open_time, At(kT0 - 600));
}

TEST(IbkrDataSource, GetBarsDropsTheNewestBarOfDataTheGatewayCallsDelayed) {
    FakeGateway gw;
    std::atomic<bool> say_delayed{true};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        if (say_delayed.load()) {
            g.Reply(ibkr::in::kErrorMessage,
                    ibkr::reply::ErrorMessage(
                        {.id = req->req_id,
                         .code = 2188,
                         .message = "Up-to-the-second historical data "
                                    "requires additional subscription"}));
        }
        g.Reply(ibkr::in::kHistoricalData,
                ibkr::reply::HistoricalData(
                    {req->req_id,
                     {RawBar(kT0 - 3600, 1), RawBar(kT0 - 900, 2),
                      RawBar(kT0 - 600, 3)}}));
        g.Reply(ibkr::in::kHistoricalDataEnd, ibkr::reply::ReqIdOnly(req->req_id));
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0);
    IbkrDataSource source(AllHoursOptions(gw, clock));  // live, unsubscribed
    auto opens = [&](std::int64_t from) {
        std::vector<Timestamp> out;
        auto bars = source.GetBars("NQ", types::Timeframe::kM5, At(from),
                                   At(kT0));
        EXPECT_TRUE(bars) << bars.error().ToString();
        for (const auto& bar : bars.value_or(std::vector<types::Bar>{})) {
            out.push_back(bar.open_time);
        }
        return out;
    };
    // kT0 - 600 is the newest and ended 5 minutes ago: it may be cut short.
    EXPECT_EQ(opens(kT0 - 3600),
              (std::vector<Timestamp>{At(kT0 - 3600), At(kT0 - 900)}));
    // The newest bar is kept when it ended long ago...
    clock->Set(kT0 + 3600);
    EXPECT_EQ(opens(kT0 - 3600).size(), 3U);
    // ...or the gateway does not say the data is delayed.
    clock->Set(kT0);
    say_delayed = false;
    EXPECT_EQ(opens(kT0 - 3600).size(), 3U);
}

TEST(IbkrDataSource, ACallbackMayCallBackIntoTheDataSource) {
    FakeGateway gw;
    gw.OnRequest([](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id == ibkr::out::kRequestHistoricalData) {
            auto req = ibkr::request::HistoricalDataRequest(r.body);
            ASSERT_TRUE(req);
            g.Reply(ibkr::in::kHistoricalData,
                    ibkr::reply::HistoricalData(
                        {req->req_id, {RawBar(kT0 - 600, 1)}}));
            g.Reply(ibkr::in::kHistoricalDataEnd,
                    ibkr::reply::ReqIdOnly(req->req_id));
        }
        if (r.id == ibkr::out::kRequestMarketData) {
            auto req = ibkr::request::MarketDataRequest(r.body);
            ASSERT_TRUE(req);
            g.Reply(ibkr::in::kTickPrice,
                    ibkr::reply::TickPrice(
                        {req->req_id, ibkr::tick::kBid, 21000, "1"}));
        }
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0);
    IbkrDataSource source(AllHoursOptions(gw, clock));
    std::atomic<int> fetched{-1};
    auto sub = source.StreamQuotes({"NQ"}, [&](const types::Quote&) {
        if (fetched.load() >= 0) {
            return;
        }
        // A network request from the callback: answered, since callbacks
        // do not run on the connection's reader thread.
        auto bars = source.GetBars("NQ", types::Timeframe::kM5,
                                   At(kT0 - 3'600), At(kT0));
        fetched = bars ? static_cast<int>(bars->size()) : 1'000;
    });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return fetched.load() >= 0; }));
    EXPECT_EQ(fetched.load(), 1);
    (*sub)->Stop();
}

TEST(IbkrDataSource, AnEmptyBookSideClearsItsPrice) {
    FakeGateway gw;
    std::atomic<std::int32_t> quote_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id == ibkr::out::kRequestMarketData) {
            quote_id = ibkr::request::MarketDataRequest(r.body)->req_id;
        }
    });
    auto clock = std::make_shared<ManualClock>();
    IbkrDataSource source(SourceOptions(gw, clock));
    std::mutex mutex;
    std::vector<types::Quote> got;
    auto sub = source.StreamQuotes({"NQ"}, [&](const types::Quote& q) {
        std::lock_guard lock(mutex);
        got.push_back(q);
    });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return quote_id.load() != 0; }));
    const auto id = quote_id.load();
    namespace tick = ibkr::tick;
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kBid, 21000, "3"}));
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kAsk, 21000.25, "4"}));
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kAsk, -1, "0"}));  // no asks
    // The size ticks after: one for the empty side, one repeating the bid's.
    gw.Reply(ibkr::in::kTickSize,
             ibkr::reply::TickSize({id, tick::kAskSize, "0"}));
    gw.Reply(ibkr::in::kTickSize,
             ibkr::reply::TickSize({id, tick::kBidSize, "3"}));
    gw.Reply(ibkr::in::kTickSize,
             ibkr::reply::TickSize({id, tick::kBidSize, "5"}));
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return got.size() == 4;
    }));
    std::this_thread::sleep_for(50ms);
    (*sub)->Stop();
    std::lock_guard lock(mutex);
    ASSERT_EQ(got.size(), 4U);  // neither ignored size tick was delivered
    EXPECT_EQ(got.back().bid, Decimal::FromInt(21000));
    EXPECT_EQ(got.back().bid_size, Decimal::FromInt(5));
    EXPECT_FALSE(got.back().ask);
    EXPECT_FALSE(got.back().ask_size);
    // Merged where it is used (the paper venue, the runner), the empty side
    // clears the old ask.
    types::Quote merged;
    for (const auto& q : got) {
        EXPECT_TRUE(q.full_book);
        merged.MergeFrom(q);
    }
    EXPECT_FALSE(merged.ask);
    EXPECT_FALSE(merged.ask_size);
}

TEST(IbkrDataSource, ReportsTheContractItsDataComesFrom) {
    FakeGateway gw;
    gw.OnRequest(AnswerContracts);
    auto clock = std::make_shared<ManualClock>();
    IbkrDataSource source(SourceOptions(gw, clock));
    EXPECT_EQ(source.Contract("NQ"), "");  // not looked up yet
    ASSERT_TRUE(source.Resolve("NQ"));
    EXPECT_EQ(source.Contract("NQ"), "NQH6");
    EXPECT_EQ(source.Contract("nq"), "NQH6");
    // 2026-03-13: inside NQH6's roll window, the next lookup moves on.
    clock->Set(1'773'403'200);
    ASSERT_TRUE(source.Resolve("NQ"));
    EXPECT_EQ(source.Contract("NQ"), "NQM6");
}

TEST(IbkrDataSource, ResolvesTheOutrightNotAnotherTradingClass) {
    FakeGateway gw;
    gw.OnRequest([](FakeGateway& g, const FakeGateway::Request& r) {
        if (r.id != ibkr::out::kRequestContractData) {
            return;
        }
        auto req = ibkr::request::ContractDataRequest(r.body);
        ASSERT_TRUE(req);
        // A Trade at Settlement listing expiring a day earlier.
        auto tas = NqContract(req->req_id, 302603, "20260319", "NQTH6");
        tas.contract.trading_class = "NQT";
        g.Reply(ibkr::in::kContractData, ibkr::reply::ContractData(tas));
        AnswerContracts(g, r);
    });
    auto clock = std::make_shared<ManualClock>();
    IbkrDataSource source(SourceOptions(gw, clock));
    auto resolved = source.Resolve("NQ");
    ASSERT_TRUE(resolved) << resolved.error().ToString();
    EXPECT_EQ(resolved->contract.con_id, 202603);
}

TEST(IbkrDataSource, BarsThatCloseDuringAReconnectAreDelivered) {
    FakeGateway gw;
    std::atomic<int> history_count{0};
    std::atomic<std::int32_t> stream_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        stream_id = req->req_id;
        ibkr::HistoricalData data{req->req_id, {}};
        if (history_count.load() == 0) {
            // Subscribed at kT0 + 100: kT0 - 300 closed, kT0 forming.
            data.bars = {RawBar(kT0 - 300, 1), RawBar(kT0, 2)};
        } else {
            // Back at kT0 + 700: kT0 and kT0 + 300 closed meanwhile.
            data.bars = {RawBar(kT0 - 300, 1), RawBar(kT0, 2),
                         RawBar(kT0 + 300, 3), RawBar(kT0 + 600, 4)};
        }
        g.Reply(ibkr::in::kHistoricalData, ibkr::reply::HistoricalData(data));
        // Counted once sent: the test's updates must follow the history.
        history_count.fetch_add(1);
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 100);
    IbkrDataSource source(AllHoursOptions(gw, clock));
    std::mutex mutex;
    std::vector<Timestamp> got;
    auto sub = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [&](const types::Symbol&, types::Timeframe, const types::Bar& bar) {
            std::lock_guard lock(mutex);
            got.push_back(bar.open_time);
        });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return history_count.load() == 1; }));
    // The next bar's first update closes kT0: proof the history was read
    // while kT0 was still forming.
    gw.Reply(ibkr::in::kHistoricalDataUpdate,
             ibkr::reply::HistoricalDataUpdate(
                 {stream_id.load(), RawBar(kT0 + 300, 3)}));
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return got.size() == 1;
    }));
    clock->Set(kT0 + 700);
    gw.DropConnection();
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return got.size() == 2;
    }));
    (*sub)->Stop();
    std::lock_guard lock(mutex);
    EXPECT_EQ(got, (std::vector<Timestamp>{At(kT0), At(kT0 + 300)}));
}

TEST(IbkrDataSource, BarsThatCloseWhileSubscribingAreDeliveredFromEveryFrame) {
    FakeGateway gw;
    auto clock = std::make_shared<ManualClock>();
    std::atomic<std::int32_t> stream_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        // Started at kT0 + 100; by the time the history comes, kT0 and
        // kT0 + 300 have closed. It comes in two frames.
        clock->Set(kT0 + 700);
        g.Reply(ibkr::in::kHistoricalData,
                ibkr::reply::HistoricalData(
                    {req->req_id, {RawBar(kT0 - 300, 1), RawBar(kT0, 2)}}));
        g.Reply(ibkr::in::kHistoricalData,
                ibkr::reply::HistoricalData(
                    {req->req_id, {RawBar(kT0 + 300, 3), RawBar(kT0 + 600, 4)}}));
        g.Reply(ibkr::in::kHistoricalDataEnd, ibkr::reply::ReqIdOnly(req->req_id));
        stream_id = req->req_id;
    });
    clock->Set(kT0 + 100);
    IbkrDataSource source(AllHoursOptions(gw, clock));
    std::mutex mutex;
    std::vector<Timestamp> got;
    auto sub = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [&](const types::Symbol&, types::Timeframe, const types::Bar& bar) {
            std::lock_guard lock(mutex);
            got.push_back(bar.open_time);
        });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return got.size() == 2;
    }));
    // kT0 + 600 was forming: it closes by the clock.
    clock->Set(kT0 + 900 + 16);
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return got.size() == 3;
    }));
    (*sub)->Stop();
    std::lock_guard lock(mutex);
    // kT0 - 300 closed before the stream started: the caller's backfill.
    EXPECT_EQ(got, (std::vector<Timestamp>{At(kT0), At(kT0 + 300),
                                           At(kT0 + 600)}));
}

TEST(IbkrDataSource, AReconnectBeforeAnyBarIsDeliveredLosesNone) {
    FakeGateway gw;
    std::atomic<int> history_count{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        ibkr::HistoricalData data{req->req_id, {}};
        if (history_count.load() == 0) {
            data.bars = {RawBar(kT0, 2)};  // the session's first bar, forming
        } else {
            data.bars = {RawBar(kT0, 2), RawBar(kT0 + 300, 3)};
        }
        g.Reply(ibkr::in::kHistoricalData, ibkr::reply::HistoricalData(data));
        g.Reply(ibkr::in::kHistoricalDataEnd, ibkr::reply::ReqIdOnly(req->req_id));
        history_count.fetch_add(1);
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 60);
    IbkrDataSource source(SourceOptions(gw, clock));
    std::mutex mutex;
    std::vector<Timestamp> got;
    auto sub = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [&](const types::Symbol&, types::Timeframe, const types::Bar& bar) {
            std::lock_guard lock(mutex);
            got.push_back(bar.open_time);
        });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return history_count.load() == 1; }));
    std::this_thread::sleep_for(50ms);  // let the client read it
    clock->Set(kT0 + 310);  // kT0 closed while away (within the grace)
    gw.DropConnection();
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return !got.empty();
    }));
    (*sub)->Stop();
    std::lock_guard lock(mutex);
    EXPECT_EQ(got, (std::vector<Timestamp>{At(kT0)}));
}

TEST(IbkrDataSource, ARollWaitsOutTheResendGap) {
    FakeGateway gw;
    std::mutex mutex;
    std::vector<std::chrono::steady_clock::time_point> sent;
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id == ibkr::out::kRequestHistoricalData) {
            std::lock_guard lock(mutex);
            sent.push_back(std::chrono::steady_clock::now());
        }
    });
    auto clock = std::make_shared<ManualClock>();
    auto options = SourceOptions(gw, clock);
    options.history_resend_gap = 400ms;
    IbkrDataSource source(options);
    auto sub = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [](const types::Symbol&, types::Timeframe, const types::Bar&) {});
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return sent.size() == 1;
    }));
    clock->Set(1'773'403'200);  // into NQH6's roll window, at once
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return sent.size() == 2;
    }));
    (*sub)->Stop();
    std::lock_guard lock(mutex);
    EXPECT_GE(sent[1] - sent[0], 390ms);
}

TEST(IbkrDataSource, ABarStreamDeliversNoBarsTheGatewayCallsDelayed) {
    FakeGateway gw;
    std::atomic<std::int32_t> stream_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        g.Reply(ibkr::in::kErrorMessage,
                ibkr::reply::ErrorMessage(
                    {.id = req->req_id,
                     .code = 2188,
                     .message = "Up-to-the-second historical data requires "
                                "additional subscription"}));
        g.Reply(ibkr::in::kHistoricalData,
                ibkr::reply::HistoricalData({req->req_id, {RawBar(kT0, 2)}}));
        g.Reply(ibkr::in::kHistoricalDataEnd, ibkr::reply::ReqIdOnly(req->req_id));
        stream_id = req->req_id;
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 100);
    IbkrDataSource source(SourceOptions(gw, clock));  // live, unsubscribed
    std::atomic<int> got{0};
    auto sub = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [&](const types::Symbol&, types::Timeframe, const types::Bar&) {
            ++got;
        });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return stream_id.load() != 0; }));
    // An update that would close kT0, and the clock past every grace.
    gw.Reply(ibkr::in::kHistoricalDataUpdate,
             ibkr::reply::HistoricalDataUpdate(
                 {stream_id.load(), RawBar(kT0 + 300, 3)}));
    clock->Set(kT0 + 900);
    std::this_thread::sleep_for(150ms);
    (*sub)->Stop();
    EXPECT_EQ(got.load(), 0);
}

TEST(IbkrDataSource, OnlyTheNewestPageOfDelayedHistoryLosesItsNewestBar) {
    FakeGateway gw;
    std::atomic<int> pages{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        ibkr::HistoricalData data{req->req_id, {}};
        if (pages.fetch_add(1) == 0) {
            data.bars = {RawBar(kT0 - 900, 3), RawBar(kT0 - 600, 4)};
        } else {
            // Older, but still within the last 30 minutes.
            data.bars = {RawBar(kT0 - 1500, 1), RawBar(kT0 - 1200, 2)};
        }
        g.Reply(ibkr::in::kHistoricalData, ibkr::reply::HistoricalData(data));
        g.Reply(ibkr::in::kHistoricalDataEnd, ibkr::reply::ReqIdOnly(req->req_id));
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0);
    auto options = AllHoursOptions(gw, clock);
    options.market_data_type = ibkr::MarketDataType::kDelayed;
    IbkrDataSource source(options);
    auto bars = source.GetBars("NQ", types::Timeframe::kM5, At(kT0 - 1500),
                               At(kT0));
    ASSERT_TRUE(bars) << bars.error().ToString();
    std::vector<Timestamp> opens;
    for (const auto& bar : *bars) {
        opens.push_back(bar.open_time);
    }
    EXPECT_EQ(pages.load(), 2);
    EXPECT_EQ(opens, (std::vector<Timestamp>{At(kT0 - 1500), At(kT0 - 1200),
                                             At(kT0 - 900)}));
}

TEST(IbkrDataSource, ACrossedQuoteIsHeldUntilTheOtherSideMoves) {
    FakeGateway gw;
    std::atomic<std::int32_t> quote_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id == ibkr::out::kRequestMarketData) {
            quote_id = ibkr::request::MarketDataRequest(r.body)->req_id;
        }
    });
    auto clock = std::make_shared<ManualClock>();
    IbkrDataSource source(SourceOptions(gw, clock));
    std::mutex mutex;
    std::vector<types::Quote> got;
    auto sub = source.StreamQuotes({"NQ"}, [&](const types::Quote& q) {
        std::lock_guard lock(mutex);
        got.push_back(q);
    });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return quote_id.load() != 0; }));
    const auto id = quote_id.load();
    namespace tick = ibkr::tick;
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kBid, 21000, "3"}));
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kAsk, 21000.25, "4"}));
    // The market moves up a point: the new bid meets the old ask first.
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kBid, 21001, "2"}));
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kAsk, 21001.25, "5"}));
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return !got.empty() && got.back().ask == Decimal::Parse("21001.25");
    }));
    (*sub)->Stop();
    std::lock_guard lock(mutex);
    ASSERT_EQ(got.size(), 3U);  // the crossed moment was not delivered
    for (const auto& q : got) {
        if (q.bid && q.ask) {
            EXPECT_LT(*q.bid, *q.ask);
        }
    }
    EXPECT_EQ(got.back().bid, Decimal::FromInt(21001));
}

// The gateway kept the subscription through an outage and sends only what
// changes: nothing from before it may go out with the new prices.
TEST(IbkrDataSource, ABookFromBeforeALostConnectionIsNotDeliveredAgain) {
    FakeGateway gw;
    std::atomic<std::int32_t> quote_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id == ibkr::out::kRequestMarketData) {
            quote_id = ibkr::request::MarketDataRequest(r.body)->req_id;
        }
    });
    auto clock = std::make_shared<ManualClock>();
    IbkrDataSource source(SourceOptions(gw, clock));
    std::mutex mutex;
    std::vector<types::Quote> got;
    auto sub = source.StreamQuotes({"NQ"}, [&](const types::Quote& q) {
        std::lock_guard lock(mutex);
        got.push_back(q);
    });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return quote_id.load() != 0; }));
    const auto id = quote_id.load();
    namespace tick = ibkr::tick;
    const auto price = [&gw](std::int32_t request, int type, double at) {
        gw.Reply(ibkr::in::kTickPrice,
                 ibkr::reply::TickPrice({request, type, at, "3"}));
    };
    const auto connection = [&gw](int code) {
        gw.Reply(ibkr::in::kErrorMessage,
                 ibkr::reply::ErrorMessage(
                     {.id = -1, .code = code, .message = "connection"}));
    };
    const auto bid_is = [&](int bid) {
        return gw.WaitFor([&] {
            std::lock_guard lock(mutex);
            return !got.empty() && got.back().bid == Decimal::FromInt(bid);
        });
    };
    price(id, tick::kBid, 21000);
    price(id, tick::kAsk, 21001);
    price(id, tick::kLast, 21000);
    connection(1100);
    price(id, tick::kBid, 20900);  // before the gateway says it is back
    ASSERT_TRUE(bid_is(20900));
    {
        std::lock_guard lock(mutex);
        EXPECT_FALSE(got.back().ask);
        EXPECT_FALSE(got.back().last);
        EXPECT_TRUE(got.back().full_book);
    }
    price(id, tick::kAsk, 20901);
    connection(1102);
    price(id, tick::kBid, 20800);  // the old request's: ignored
    ASSERT_TRUE(gw.WaitFor([&] { return quote_id.load() != id; }));
    EXPECT_EQ(gw.Connections(), 1);
    price(quote_id.load(), tick::kBid, 20700);
    ASSERT_TRUE(bid_is(20700));
    (*sub)->Stop();
    std::lock_guard lock(mutex);
    EXPECT_FALSE(got.back().ask);
    for (const auto& q : got) {
        EXPECT_NE(q.bid, Decimal::FromInt(20800));
    }
}

TEST(IbkrDataSource, ATradeIsDeliveredWhileTheBookIsCrossed) {
    FakeGateway gw;
    std::atomic<std::int32_t> quote_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id == ibkr::out::kRequestMarketData) {
            quote_id = ibkr::request::MarketDataRequest(r.body)->req_id;
        }
    });
    auto clock = std::make_shared<ManualClock>();
    IbkrDataSource source(SourceOptions(gw, clock));
    std::mutex mutex;
    std::vector<types::Quote> got;
    auto sub = source.StreamQuotes({"NQ"}, [&](const types::Quote& q) {
        std::lock_guard lock(mutex);
        got.push_back(q);
    });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return quote_id.load() != 0; }));
    const auto id = quote_id.load();
    namespace tick = ibkr::tick;
    // An auction's crossed book: bid above ask, held back...
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kBid, 21001, "3"}));
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kAsk, 21000.5, "4"}));
    // ...but each trade during it is delivered.
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kLast, 21000.75, "1"}));
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice({id, tick::kLast, 21000.5, "2"}));
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return got.size() >= 3;
    }));
    std::this_thread::sleep_for(50ms);
    (*sub)->Stop();
    std::lock_guard lock(mutex);
    // The bid alone, then one quote per trade; the crossing ask is not, and
    // the trades carry the book as last delivered.
    ASSERT_EQ(got.size(), 3U);
    EXPECT_FALSE(got[0].ask);
    EXPECT_EQ(got[1].last, Decimal::Parse("21000.75").value());
    EXPECT_EQ(got[2].last, Decimal::Parse("21000.5").value());
    for (const auto& q : got) {
        EXPECT_EQ(q.bid, Decimal::FromInt(21001));
        EXPECT_FALSE(q.ask);
    }
}

// The gateway's own link to IBKR drops with a bar half formed: the clock must
// not close it as it stands. It comes whole once the link is back.
TEST(IbkrDataSource, ABarCutShortByALostConnectionIsNotDelivered) {
    FakeGateway gw;
    std::atomic<int> history_count{0};
    std::atomic<std::int32_t> bars_id{0};
    std::atomic<std::int32_t> quote_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id == ibkr::out::kRequestMarketData) {
            quote_id = ibkr::request::MarketDataRequest(r.body)->req_id;
        }
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        const auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        bars_id = req->req_id;
        ibkr::HistoricalData data{req->req_id, {RawBar(kT0, 2)}};
        if (history_count.load() > 0) {
            data.bars = {RawBar(kT0, 7), RawBar(kT0 + 300, 8)};
        }
        g.Reply(ibkr::in::kHistoricalData, ibkr::reply::HistoricalData(data));
        history_count.fetch_add(1);
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 30);
    IbkrDataSource source(AllHoursOptions(gw, clock));
    std::mutex mutex;
    std::vector<types::Bar> got;
    auto bars = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [&](const types::Symbol&, types::Timeframe, const types::Bar& bar) {
            std::lock_guard lock(mutex);
            got.push_back(bar);
        });
    ASSERT_TRUE(bars);
    ASSERT_TRUE(gw.WaitFor([&] { return history_count.load() == 1; }));
    std::atomic<int> quotes_seen{0};
    auto quotes = source.StreamQuotes(
        {"NQ"}, [&](const types::Quote&) { quotes_seen.fetch_add(1); });
    ASSERT_TRUE(quotes);
    ASSERT_TRUE(gw.WaitFor([&] { return quote_id.load() != 0; }));
    const auto connection = [&gw](int code) {
        gw.Reply(ibkr::in::kErrorMessage,
                 ibkr::reply::ErrorMessage(
                     {.id = -1, .code = code, .message = "connection"}));
    };
    connection(1100);
    gw.Reply(
        ibkr::in::kHistoricalDataUpdate,
        ibkr::reply::HistoricalDataUpdate({bars_id.load(), RawBar(kT0, 3)}));
    // A quote behind them: once it is seen, they have been handled.
    gw.Reply(ibkr::in::kTickPrice,
             ibkr::reply::TickPrice(
                 {quote_id.load(), ibkr::tick::kBid, 21000, "3"}));
    ASSERT_TRUE(gw.WaitFor([&] { return quotes_seen.load() == 1; }));
    clock->Set(kT0 + 330);               // past the bar's close and the grace
    std::this_thread::sleep_for(100ms);  // some ticks of the stream
    {
        std::lock_guard lock(mutex);
        EXPECT_TRUE(got.empty());
    }
    connection(1102);
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return !got.empty();
    }));
    EXPECT_EQ(gw.Connections(), 1);
    (*bars)->Stop();
    (*quotes)->Stop();
    std::lock_guard lock(mutex);
    ASSERT_EQ(got.size(), 1U);
    EXPECT_EQ(got[0].open_time, At(kT0));
    EXPECT_EQ(got[0].close, Decimal::FromInt(7));
}

TEST(IbkrDataSource, TheFormingBarSurvivesACatchUp) {
    FakeGateway gw;
    std::atomic<int> history_count{0};
    std::atomic<std::int32_t> stream_id{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        stream_id = req->req_id;
        ibkr::HistoricalData data{req->req_id, {}};
        if (history_count.load() == 0) {
            data.bars = {RawBar(kT0 - 300, 1), RawBar(kT0, 2)};
        } else {
            // kT0 + 300 closed while away; kT0 + 600 forming, and no update
            // for it follows (the market went quiet).
            data.bars = {RawBar(kT0, 2), RawBar(kT0 + 300, 3),
                         RawBar(kT0 + 600, 4)};
        }
        g.Reply(ibkr::in::kHistoricalData, ibkr::reply::HistoricalData(data));
        // Counted once sent: the test's updates must follow the history.
        history_count.fetch_add(1);
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 100);
    IbkrDataSource source(AllHoursOptions(gw, clock));
    std::mutex mutex;
    std::vector<Timestamp> got;
    auto sub = source.StreamBars(
        {"NQ"}, types::Timeframe::kM5,
        [&](const types::Symbol&, types::Timeframe, const types::Bar& bar) {
            std::lock_guard lock(mutex);
            got.push_back(bar.open_time);
        });
    ASSERT_TRUE(sub);
    ASSERT_TRUE(gw.WaitFor([&] { return history_count.load() == 1; }));
    gw.Reply(ibkr::in::kHistoricalDataUpdate,
             ibkr::reply::HistoricalDataUpdate(
                 {stream_id.load(), RawBar(kT0 + 300, 3)}));
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return got.size() == 1;  // kT0
    }));
    clock->Set(kT0 + 700);
    gw.DropConnection();
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return got.size() == 2;  // kT0 + 300, caught up
    }));
    // The bar that was forming at the catch-up closes by the clock.
    clock->Set(kT0 + 900 + 16);
    ASSERT_TRUE(gw.WaitFor([&] {
        std::lock_guard lock(mutex);
        return got.size() == 3;
    }));
    (*sub)->Stop();
    std::lock_guard lock(mutex);
    EXPECT_EQ(got, (std::vector<Timestamp>{At(kT0), At(kT0 + 300),
                                           At(kT0 + 600)}));
}

TEST(IbkrDataSource, GetBarsWaitsOutAPacingViolationOnce) {
    FakeGateway gw;
    std::atomic<int> history_count{0};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        AnswerContracts(g, r);
        if (r.id != ibkr::out::kRequestHistoricalData) {
            return;
        }
        auto req = ibkr::request::HistoricalDataRequest(r.body);
        ASSERT_TRUE(req);
        if (history_count.fetch_add(1) == 0) {
            g.Reply(ibkr::in::kErrorMessage,
                    ibkr::reply::ErrorMessage(
                        {.id = req->req_id,
                         .code = 162,
                         .message = "Historical Market Data Service error "
                                    "message:API historical data query "
                                    "cancelled: pacing violation"}));
            return;
        }
        g.Reply(ibkr::in::kHistoricalData,
                ibkr::reply::HistoricalData({req->req_id, {RawBar(kT0, 1)}}));
        g.Reply(ibkr::in::kHistoricalDataEnd, ibkr::reply::ReqIdOnly(req->req_id));
    });
    auto clock = std::make_shared<ManualClock>();
    clock->Set(kT0 + 600);
    auto options = SourceOptions(gw, clock);
    std::vector<std::chrono::milliseconds> slept;
    options.sleep = [&](std::chrono::milliseconds d) { slept.push_back(d); };
    IbkrDataSource source(options);
    auto bars = source.GetBars("NQ", types::Timeframe::kM5, At(kT0),
                               At(kT0 + 300));
    ASSERT_TRUE(bars) << bars.error().ToString();
    EXPECT_EQ(bars->size(), 1U);
    EXPECT_NE(std::ranges::find(slept, std::chrono::milliseconds(15'000)),
              slept.end());
}

TEST(IbkrDataSource, AFrozenGatewayIsReconnected) {
    FakeGateway gw;
    std::atomic<bool> frozen{true};
    gw.OnRequest([&](FakeGateway& g, const FakeGateway::Request& r) {
        if (!frozen) {
            AnswerContracts(g, r);
        }
    });
    auto clock = std::make_shared<ManualClock>();
    auto options = SourceOptions(gw, clock);
    options.request_timeout = 300ms;
    IbkrDataSource source(options);
    auto first = source.Resolve("NQ");
    ASSERT_FALSE(first);
    EXPECT_EQ(first.error().category, types::ErrorCategory::kTimeout);
    frozen = false;
    auto second = source.Resolve("NQ");
    ASSERT_TRUE(second) << second.error().ToString();
    EXPECT_EQ(gw.Connections(), 2);  // the frozen session was closed
}

}  // namespace
}  // namespace kestrel::data
