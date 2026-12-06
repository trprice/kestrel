// The daily P&L report: formatting and splitting (RunReport), and reading
// recorded runs back (RunReportDbTest, run only when KESTREL_TEST_DBNAME is
// set; see bar_store_test.cpp). Nothing here posts anywhere: the Discord
// test goes through a fake HTTP client.

#include "kestrel/db/run_report.hpp"
#include "kestrel/reporting/run_report.hpp"

#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sstream>

#include "db_fixture.hpp"
#include "kestrel/config/configuration.hpp"
#include "kestrel/db/trade_store.hpp"
#include "kestrel/net/alerts.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using std::chrono::hours;
using std::chrono::minutes;
using std::chrono::seconds;

types::Timestamp T(const char* iso) {
    auto t = types::ParseIso8601(iso);
    if (!t) {
        throw std::runtime_error(t.error().ToString());
    }
    return *t;
}

const types::Timestamp kNow = T("2021-06-02T00:00:00Z");

db::ReportOptions Options() {
    db::ReportOptions options;
    options.now = kNow;
    return options;
}

db::PnlByQuote Usd(const char* realized, const char* unrealized) {
    return {{"USD", db::PnlTotals{D(realized), D(unrealized)}}};
}

// A paper BTC/USD run, going: 12.50 realized and 3.256 unrealized over the
// day, 22.50 and 8.256 since it started.
db::ReportedRun PaperRun() {
    db::ReportedRun run;
    run.run_id = 41;
    run.strategy = "trend_ensemble";
    run.venue = "binanceus";
    run.mode = "paper";
    run.started = kNow - hours(72);
    run.first_snapshot = run.started + minutes(1);
    run.last_snapshot = kNow - minutes(1);
    run.first = Usd("0", "0");
    run.day_start = Usd("10", "5");
    run.latest = Usd("22.5", "8.256");
    run.buys = 2;
    run.sells = 1;
    run.symbols.push_back(
        {"BTC/USD", D("0.015"), D("105"), D("100"), D("84"), {}});
    return run;
}

std::vector<std::string> Lines(const std::vector<db::ReportedRun>& runs) {
    return reporting::FormatRunReport(runs, Options());
}

bool Contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

TEST(RunReport, AGoingPaperRunIsOneLine) {
    const auto lines = Lines({PaperRun()});
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_EQ(lines[0], "24 h to 2021-06-02 00:00Z: 1 going");
    EXPECT_EQ(lines[1],
              "#41 trend_ensemble BTC/USD (binanceus paper): day +15.76 (r "
              "+12.50 u +3.26), start +30.76 (r +22.50 u +8.26), 3 fills (2 "
              "buy 1 sell), pos 0.015, held day +5.00% start +25.00%");
    EXPECT_TRUE(lines[2].starts_with("r realized, u unrealized"));
}

TEST(RunReport, SinceStartLeavesOutWhatTheFirstLivePositionHadGained) {
    auto run = PaperRun();
    run.mode = "live";
    // A live account's coins, valued at their cost basis, 40 up already.
    run.first = Usd("0", "40");
    run.latest = Usd("3", "45");
    run.day_start.reset();
    const auto since_start = reporting::SinceStart(run);
    ASSERT_TRUE(since_start);
    ASSERT_TRUE(since_start->contains("USD"));
    EXPECT_EQ(since_start->at("USD").realized, D("3"));
    EXPECT_EQ(since_start->at("USD").unrealized, D("5"));
    // A run with no snapshot before the day began: the day is all of it.
    const auto day = reporting::OverTheDay(run);
    ASSERT_TRUE(day);
    EXPECT_EQ(day->at("USD").Total(), D("8"));

    run.day_start = Usd("1", "50");
    const auto over_day = reporting::OverTheDay(run);
    ASSERT_TRUE(over_day);
    EXPECT_EQ(over_day->at("USD").realized, D("2"));
    EXPECT_EQ(over_day->at("USD").unrealized, D("-5"));
}

TEST(RunReport, PaperRunConservesPnlWhenFillsPrecedeFirstSnapshot) {
    auto run = PaperRun();
    run.mode = "paper";
    run.day_start.reset();
    // Entered at t = 10 s, up +10 unrealized at first_snapshot (t = 60 s),
    // then closed flat at +10 realized: total P&L since t = 0 is +10, not 0.
    run.first = Usd("0", "10");
    run.latest = Usd("10", "0");
    const auto flat = reporting::SinceStart(run);
    ASSERT_TRUE(flat);
    EXPECT_EQ(flat->at("USD").realized, D("10"));
    EXPECT_EQ(flat->at("USD").unrealized, D("0"));
    EXPECT_EQ(flat->at("USD").Total(), D("10"));

    // Also realized +10 and still +20 unrealized before first_snapshot; paper
    // starts at {0, 0} and does not even require `run.first` to be populated.
    run.first.reset();
    run.latest = Usd("10", "20");
    const auto open = reporting::SinceStart(run);
    ASSERT_TRUE(open);
    EXPECT_EQ(open->at("USD").Total(), D("30"));
    EXPECT_EQ(reporting::OverTheDay(run)->at("USD").Total(), D("30"));
}

TEST(RunReport, LiveRunConservesPnlWhenCarriedInventorySellsBeforeSnapshot) {
    auto run = PaperRun();
    run.mode = "live";
    run.day_start.reset();
    // Carried-in inventory had +100 unrealized at t = 0; half was sold at
    // t = 15 s before first_snapshot, so first records {r: +50, u: +50}.
    // With no further price move, neither realized nor unrealized changed.
    run.first = Usd("50", "50");
    run.latest = Usd("50", "50");
    const auto unchanged = reporting::SinceStart(run);
    ASSERT_TRUE(unchanged);
    EXPECT_EQ(unchanged->at("USD").realized, D("0"));
    EXPECT_EQ(unchanged->at("USD").unrealized, D("0"));
    EXPECT_EQ(unchanged->at("USD").Total(), D("0"));
    EXPECT_EQ(reporting::OverTheDay(run)->at("USD").Total(), D("0"));

    // Remaining half rises by +2 and is sold ({r: +102, u: 0}): conserved
    // change since first_snapshot is +2.
    run.latest = Usd("102", "0");
    const auto after_exit = reporting::SinceStart(run);
    ASSERT_TRUE(after_exit);
    EXPECT_EQ(after_exit->at("USD").realized, D("52"));
    EXPECT_EQ(after_exit->at("USD").unrealized, D("-50"));
    EXPECT_EQ(after_exit->at("USD").Total(), D("2"));
}

TEST(RunReport, MultiCurrencyPnlGroupsQuotesAndPreservesCryptoPrecision) {
    EXPECT_EQ(db::QuoteCurrency("BTC/USD"), "USD");
    EXPECT_EQ(db::QuoteCurrency("ZEC/USDT"), "USDT");
    EXPECT_EQ(db::QuoteCurrency("ETH/BTC"), "BTC");
    EXPECT_EQ(db::QuoteCurrency("AAPL"), "USD");
    EXPECT_EQ(db::QuoteCurrency("BRK.B"), "USD");

    EXPECT_EQ(reporting::Money(D("15.756"), "USD"), "+15.76");
    EXPECT_EQ(reporting::Money(D("0.004"), "USD"), "0.00");
    EXPECT_EQ(reporting::Money(D("0.004"), "USDT"), "0.00");
    EXPECT_EQ(reporting::Money(D("0.004"), "USDC"), "0.00");
    EXPECT_EQ(reporting::Money(D("0.004"), "BTC"), "+0.004");
    EXPECT_EQ(reporting::Money(D("0.00400000"), "BTC"), "+0.004");
    EXPECT_EQ(reporting::Money(D("-0.000123456"), "ETH"), "-0.00012346");
    EXPECT_EQ(reporting::Money(D("1.5"), "BTC"), "+1.50");
    EXPECT_EQ(reporting::Money(D("0"), "BTC"), "0.00");
    EXPECT_EQ(reporting::Money(D("100000000000"), "SHIB"),
              "+100000000000.00");
    EXPECT_EQ(reporting::Money(D("-100000000000.5"), "SHIB"),
              "-100000000000.50");

    // Single non-fiat pair: preserves fractional BTC and names BTC.
    auto btc_only = PaperRun();
    btc_only.mode = "live";
    btc_only.symbols = {{"ETH/BTC", D("2"), D("0.06"), D("0.059"), {}, {}}};
    btc_only.first = {{"BTC", {D("0"), D("0")}}};
    btc_only.day_start = {{"BTC", {D("0"), D("0")}}};
    btc_only.latest = {{"BTC", {D("0.003"), D("0.001")}}};
    const auto btc_lines = Lines({btc_only});
    EXPECT_TRUE(Contains(
        btc_lines[1],
        "ETH/BTC (binanceus live): day +0.004 BTC (r +0.003 u +0.001), "
        "start +0.004 BTC (r +0.003 u +0.001)"))
        << btc_lines[1];

    // Multi-currency run: BTC, USD, and USDT stay separate, never summed.
    auto mixed = PaperRun();
    mixed.mode = "live";
    mixed.symbols = {{"BTC/USD", D("0.01"), D("105"), {}, {}, {}},
                     {"ETH/BTC", D("1"), D("0.06"), {}, {}, {}},
                     {"ZEC/USDT", D("2"), D("50"), {}, {}, {}}};
    mixed.first = {{"BTC", {D("0"), D("0")}},
                   {"USD", {D("0"), D("0")}},
                   {"USDT", {D("0"), D("0")}}};
    mixed.day_start = mixed.first;
    mixed.latest = {{"BTC", {D("0.003"), D("0.001")}},
                    {"USD", {D("12.5"), D("3.26")}},
                    {"USDT", {D("1.1"), D("-1.52")}}};
    const auto mixed_lines = Lines({mixed});
    EXPECT_TRUE(Contains(
        mixed_lines[1],
        "day +0.004 BTC (r +0.003 u +0.001); +15.76 USD (r +12.50 u +3.26); "
        "-0.42 USDT (r +1.10 u -1.52)"))
        << mixed_lines[1];
}

TEST(RunReport, LiveRunsSortAheadOfPaperRunsInEverySection) {
    auto paper_going_1 = PaperRun();
    paper_going_1.run_id = 10;
    auto paper_going_2 = PaperRun();
    paper_going_2.run_id = 20;
    auto live_going = PaperRun();
    live_going.run_id = 50;
    live_going.mode = "live";

    auto paper_ended = PaperRun();
    paper_ended.run_id = 11;
    paper_ended.ended = kNow - hours(2);
    auto live_ended = PaperRun();
    live_ended.run_id = 51;
    live_ended.mode = "live";
    live_ended.ended = kNow - hours(1);

    auto paper_stale = PaperRun();
    paper_stale.run_id = 12;
    paper_stale.last_snapshot = kNow - hours(3);
    auto live_stale = PaperRun();
    live_stale.run_id = 52;
    live_stale.mode = "live";
    live_stale.last_snapshot = kNow - hours(4);

    const auto lines =
        Lines({paper_going_1, paper_ended, paper_stale, paper_going_2,
               live_going, live_ended, live_stale});
    ASSERT_EQ(lines.size(), 9u);
    EXPECT_EQ(lines[0],
              "24 h to 2021-06-02 00:00Z: 3 going (1 live, 2 paper), "
              "2 ended (1 live, 1 paper), 2 stale (1 live, 1 paper)");
    EXPECT_TRUE(lines[1].starts_with("#50 "));
    EXPECT_TRUE(lines[2].starts_with("#10 "));
    EXPECT_TRUE(lines[3].starts_with("#20 "));
    EXPECT_TRUE(lines[4].starts_with("#51 "));
    EXPECT_TRUE(lines[5].starts_with("#11 "));
    EXPECT_TRUE(lines[6].starts_with("#52 "));
    EXPECT_TRUE(lines[7].starts_with("#12 "));
}

TEST(RunReport, LiveRunsAreNotComparedWithHolding) {
    auto run = PaperRun();
    run.mode = "live";
    const auto lines = Lines({run});
    EXPECT_TRUE(Contains(lines[1], "(binanceus live)"));
    EXPECT_FALSE(Contains(lines[1], "held"));
}

TEST(RunReport, ASilentRunIsStale) {
    auto stale = PaperRun();
    stale.run_id = 7;
    stale.last_snapshot = kNow - hours(3);
    auto never = PaperRun();
    never.run_id = 8;
    never.started = kNow - hours(2);
    never.last_snapshot.reset();
    never.latest.reset();
    never.first.reset();
    never.symbols.clear();
    const auto lines = Lines({stale, never, PaperRun()});
    ASSERT_EQ(lines.size(), 5u);
    EXPECT_EQ(lines[0], "24 h to 2021-06-02 00:00Z: 1 going, 2 stale");
    EXPECT_TRUE(lines[1].starts_with("#41 "));  // going runs first
    EXPECT_EQ(lines[2],
              "#7 trend_ensemble BTC/USD (binanceus paper): STALE, no P&L "
              "snapshot since 2021-06-01 21:00Z (3 h ago), start +30.76 then");
    EXPECT_EQ(lines[3],
              "#8 trend_ensemble (binanceus paper): STALE, no P&L snapshot "
              "since it started 2021-06-01 22:00Z (2 h ago)");
}

TEST(RunReport, ARunJustStartedIsNotStaleYet) {
    auto run = PaperRun();
    run.started = kNow - minutes(10);
    run.first_snapshot.reset();
    run.last_snapshot.reset();
    run.latest.reset();
    run.first.reset();
    run.day_start.reset();
    run.symbols.clear();
    run.buys = 0;
    run.sells = 0;
    const auto lines = Lines({run});
    EXPECT_EQ(lines[0], "24 h to 2021-06-02 00:00Z: 1 going");
    EXPECT_EQ(lines[1],
              "#41 trend_ensemble (binanceus paper): no P&L snapshot yet, no "
              "fills");
}

TEST(RunReport, RunsSilentForDaysAreOnlyCounted) {
    std::vector<db::ReportedRun> runs;
    for (std::int64_t id : {3, 5}) {
        auto run = PaperRun();
        run.run_id = id;
        run.started = kNow - hours(24 * 30);
        run.last_snapshot = kNow - hours(24 * 8);
        runs.push_back(run);
    }
    const auto lines = Lines(runs);
    ASSERT_EQ(lines.size(), 2u);  // no run lines, so no legend
    EXPECT_EQ(lines[0], "24 h to 2021-06-02 00:00Z: 0 going");
    EXPECT_EQ(lines[1], "2 runs never ended and silent over 7 days: #3, #5");
}

TEST(RunReport, EndedRunsSayWhen) {
    auto run = PaperRun();
    run.ended = T("2021-06-01T18:30:00Z");
    run.last_snapshot = run.ended;
    const auto lines = Lines({run, PaperRun()});
    EXPECT_EQ(lines[0], "24 h to 2021-06-02 00:00Z: 1 going, 1 ended");
    EXPECT_TRUE(lines[2].starts_with(
        "#41 trend_ensemble BTC/USD (binanceus paper), ended 2021-06-01 "
        "18:30Z: day +15.76"));
    // What it held is as of its end, not the account's since.
    EXPECT_TRUE(Contains(lines[2], "3 fills (2 buy 1 sell), pos at end 0.015,"))
        << lines[2];
    EXPECT_TRUE(Contains(lines[1], "3 fills (2 buy 1 sell), pos 0.015,"))
        << lines[1];

    run.symbols[0].quantity = D("0");
    EXPECT_TRUE(Contains(Lines({run})[1], "fills (2 buy 1 sell), flat at end"));
}

TEST(RunReport, ALiveRunCallsOutWhatWasCarriedIn) {
    auto run = PaperRun();
    run.mode = "live";
    run.symbols[0].quantity = D("0.00026985");
    run.symbols[0].carried_in = D("0.00001990");
    EXPECT_TRUE(Contains(Lines({run})[1],
                         "pos 0.00026985 (0.0000199 carried in)"))
        << Lines({run})[1];

    // Nothing carried in, or a paper run's (whose first snapshot is its own):
    // no note.
    run.symbols[0].carried_in = D("0");
    EXPECT_FALSE(Contains(Lines({run})[1], "carried in"));
    // Below zero (a fill applied after the snapshot it was timed before):
    // no note.
    run.symbols[0].carried_in = D("-0.00000005");
    EXPECT_FALSE(Contains(Lines({run})[1], "carried in"));
    // More than is held, after the run sold some of it: at most what is held.
    run.symbols[0].carried_in = D("0.5");
    EXPECT_TRUE(Contains(Lines({run})[1],
                         "pos 0.00026985 (0.00026985 carried in)"))
        << Lines({run})[1];
    // A short position: no note.
    run.symbols[0].quantity = D("-0.1");
    EXPECT_FALSE(Contains(Lines({run})[1], "carried in"));
    run.symbols[0].quantity = D("0.00026985");
    run.mode = "paper";
    EXPECT_FALSE(Contains(Lines({run})[1], "carried in"));
}

TEST(RunReport, SeveralSymbolsAreNamed) {
    auto run = PaperRun();
    run.symbols.push_back({"ETH/USD", D("-0.25"), D("90"), {}, D("100"), {}});
    run.symbols.push_back({"SOL/USD", D("0"), {}, {}, {}, {}});
    const auto lines = Lines({run});
    EXPECT_TRUE(Contains(lines[1], "BTC/USD,ETH/USD,SOL/USD (binanceus"));
    EXPECT_TRUE(Contains(lines[1], "pos BTC/USD 0.015, ETH/USD -0.25,"));
    // ETH has no mark from the day's start, in a run older than the day.
    EXPECT_TRUE(Contains(lines[1],
                         "held BTC/USD day +5.00% start +25.00%; ETH/USD day "
                         "? start -10.00%"));
    EXPECT_FALSE(Contains(lines[1], "SOL/USD day"));
}

TEST(RunReport, ARunStartedInsideTheDayIsHeldFromItsFirstMark) {
    auto run = PaperRun();
    run.started = kNow - hours(5);
    run.day_start.reset();
    run.symbols[0].day_start_mark.reset();
    EXPECT_TRUE(Contains(Lines({run})[1], "held day +25.00% start +25.00%"));
}

TEST(RunReport, ARunStartedJustBeforeDayWithFirstSnapshotInsideAlignsHeld) {
    auto run = PaperRun();
    // Started 30 s before `now - 24 h`, first snapshot 30 s after `now - 24 h`:
    // both `OverTheDay` and `Held` have no pre-day snapshot and use the start
    // baseline rather than printing `held day ?`.
    run.started = kNow - hours(24) - seconds(30);
    run.first_snapshot = kNow - hours(24) + seconds(30);
    run.day_start.reset();
    run.symbols[0].day_start_mark.reset();
    const auto lines = Lines({run});
    EXPECT_TRUE(Contains(lines[1], "day +30.76 (r +22.50 u +8.26)"))
        << lines[1];
    EXPECT_TRUE(Contains(lines[1], "held day +25.00% start +25.00%"))
        << lines[1];
}

TEST(RunReport, AStaleRunNamesItsRestart) {
    auto crashed = PaperRun();
    crashed.run_id = 7;
    crashed.last_snapshot = kNow - hours(3);
    auto restart = PaperRun();
    restart.run_id = 9;
    restart.started = kNow - hours(2);
    // Same strategy on another pair, or before the crash: not its restart.
    auto other_pair = restart;
    other_pair.run_id = 10;
    other_pair.symbols[0].symbol = "ETH/USD";
    auto earlier = restart;
    earlier.run_id = 8;
    earlier.started = kNow - hours(4);
    const auto lines = Lines({crashed, earlier, restart, other_pair});
    const auto stale = std::ranges::find_if(
        lines, [](const auto& l) { return l.starts_with("#7 "); });
    ASSERT_NE(stale, lines.end());
    EXPECT_TRUE(Contains(*stale, ": STALE, replaced by #9, no P&L snapshot"))
        << *stale;

    // No later run like it: just stale.
    EXPECT_FALSE(Contains(Lines({crashed, other_pair})[2], "replaced"));

    // A paper run recorded before Dec 6 2026 under the paper venue's name is
    // matched with its restart on the provider; a live run never is.
    auto legacy = crashed;
    legacy.venue = "paper";
    const auto legacy_lines = Lines({legacy, restart});
    EXPECT_TRUE(Contains(legacy_lines[2], "replaced by #9")) << legacy_lines[2];
    auto live_crash = legacy;
    live_crash.mode = "live";
    auto live_restart = restart;
    live_restart.mode = "live";
    const auto live_lines = Lines({live_crash, live_restart});
    EXPECT_FALSE(Contains(live_lines[2], "replaced")) << live_lines[2];
}

TEST(RunReport, AFlatRunSaysSo) {
    auto run = PaperRun();
    run.symbols[0].quantity = D("0");
    EXPECT_TRUE(Contains(Lines({run})[1], "fills (2 buy 1 sell), flat, held"));
}

TEST(RunReport, NoRunsIsStillAReport) {
    EXPECT_EQ(Lines({}),
              std::vector<std::string>{"24 h to 2021-06-02 00:00Z: 0 going"});
}

TEST(RunReport, AShortReportIsOneMessage) {
    const auto messages = reporting::SplitReport({"a", "b"}, 100);
    EXPECT_EQ(messages, std::vector<std::string>{"a\nb"});
    EXPECT_EQ(reporting::SplitReport({}, 100), std::vector<std::string>{""});
}

TEST(RunReport, ALongReportIsSplitBetweenLines) {
    std::vector<std::string> lines;
    lines.reserve(40);
    for (int i = 0; i < 40; ++i) {
        lines.push_back("line " + std::to_string(i) + std::string(40, 'x'));
    }
    const auto messages = reporting::SplitReport(lines, 300);
    ASSERT_GT(messages.size(), 1u);
    std::vector<std::string> joined;
    for (std::size_t i = 0; i < messages.size(); ++i) {
        EXPECT_LE(messages[i].size(), 300u);
        const std::string marker = "part " + std::to_string(i + 1) + " of " +
                                   std::to_string(messages.size()) + "\n";
        ASSERT_TRUE(messages[i].starts_with(marker)) << messages[i];
        std::stringstream rest(messages[i].substr(marker.size()));
        for (std::string line; std::getline(rest, line);) {
            joined.push_back(line);
        }
    }
    EXPECT_EQ(joined, lines);  // every line, whole and in order
}

TEST(RunReport, ALineLongerThanAMessageIsCutAndTinyBudgetsNeverOverflow) {
    const std::string euro = "\xE2\x82\xAC";
    // Cuts before the 3-byte euro sign (not mid-codepoint) and adds "...".
    EXPECT_EQ(reporting::SplitReport({"ab" + euro + "xyz", "c"}, 7),
              std::vector<std::string>{"ab...\nc"});
    // When budget <= 3, cuts UTF-8-safely without "..." and fits max_bytes.
    EXPECT_EQ(reporting::SplitReport({"a" + euro}, 3),
              std::vector<std::string>{"a"});
    EXPECT_EQ(reporting::SplitReport({"abcdef", "ghijkl"}, 0),
              std::vector<std::string>{""});

    // Budgets at or below the part-header size never emit "part 1 of 1" or
    // exceed `max_bytes`.
    for (std::size_t budget : {1u, 4u, 12u, 18u, 25u}) {
        const auto parts =
            reporting::SplitReport({"alpha-line", "beta-line"}, budget);
        ASSERT_FALSE(parts.empty());
        for (const std::string& part : parts) {
            EXPECT_LE(part.size(), budget) << "budget=" << budget;
            EXPECT_FALSE(part.starts_with("part 1 of 1\n")) << part;
        }
    }

    // Marker growth past 9999 parts converges without exceeding `max_bytes`.
    const std::vector<std::string> many(10'005, "abcdefgh");
    const auto wide = reporting::SplitReport(many, 28);
    ASSERT_EQ(wide.size(), 10'005u);
    EXPECT_TRUE(wide.front().starts_with("part 1 of 10005\n"));
    EXPECT_TRUE(wide.back().starts_with("part 10005 of 10005\n"));
    for (const std::string& part : wide) {
        EXPECT_LE(part.size(), 28u);
    }
}

// Records each post and answers 204, or fails with `failure` if set.
class FakeWebhook : public net::HttpClient {
   public:
    types::Result<net::HttpResponse> Send(
        const net::HttpRequest& request) override {
        std::lock_guard lock(mMutex);
        contents.push_back(
            nlohmann::json::parse(request.body)["content"].get<std::string>());
        if (failure) {
            return std::unexpected(*failure);
        }
        return net::HttpResponse{204, "", {}};
    }
    std::vector<std::string> contents;
    std::optional<types::Error> failure;

   private:
    std::mutex mMutex;
};

// What the default logger gets while it is attached.
class LogLines final : public spdlog::sinks::base_sink<std::mutex> {
   public:
    bool WaitFor(std::string_view text) {
        std::unique_lock lock(mMutex);
        return mChanged.wait_for(lock, std::chrono::seconds(5), [&] {
            return std::ranges::any_of(mLines, [&](const std::string& line) {
                return Contains(line, std::string(text));
            });
        });
    }
    std::string All() {
        std::lock_guard lock(mMutex);
        std::string all;
        for (const auto& line : mLines) {
            all += line + "\n";
        }
        return all;
    }

   protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        {
            std::lock_guard lock(mMutex);
            mLines.emplace_back(msg.payload.data(), msg.payload.size());
        }
        mChanged.notify_all();
    }
    void flush_() override {}

   private:
    std::mutex mMutex;
    std::condition_variable mChanged;
    std::vector<std::string> mLines;
};

// The alerts and the report each post to their own webhook, with every
// credential from the configuration (config::AlertSecrets) masked: an error
// quoting the other webhook, or its token alone, shows neither, whether it
// is returned or logged.
TEST(RunReport, NeitherWebhookLeaksThroughTheOther) {
    const std::string alerts_token = "alerts-tok_A1";
    const std::string report_token = "report-tok_B2";
    const std::string alerts_url =
        "https://discord.com/api/webhooks/111/" + alerts_token;
    const std::string report_url =
        "https://discord.com/api/webhooks/222/" + report_token;
    config::LoadOptions load;
    load.getenv = [&](const std::string& name) -> std::optional<std::string> {
        if (name == "KESTREL_ALERTS_DISCORD_WEBHOOK_URL") {
            return alerts_url;
        }
        if (name == "KESTREL_ALERTS_REPORT_WEBHOOK_URL") {
            return report_url;
        }
        return std::nullopt;
    };
    load.base_dir =
        std::filesystem::temp_directory_path() / "kestrel-no-such-dir";
    auto cfg = config::KrakenConfiguration::Parse(
        "[general]\nprovider = \"kraken\"\nmode = \"paper\"\n"
        "symbols = [\"BTC/USD\"]\n",
        load);
    ASSERT_OK(cfg);
    const auto secrets = config::AlertSecrets(*cfg);

    types::Error error;
    error.category = types::ErrorCategory::kServer;
    error.message = "502 from " + report_url + " and " + alerts_url +
                    "; paths 222/" + report_token + " 111/" + alerts_token +
                    "; tokens " + report_token + " " + alerts_token;
    const auto leaks = [&](const std::string& text) {
        for (const std::string& secret :
             {alerts_url, report_url, "111/" + alerts_token,
              "222/" + report_token, alerts_token, report_token}) {
            if (Contains(text, secret)) {
                return true;
            }
        }
        return false;
    };

    for (const std::string& webhook : {alerts_url, report_url}) {
        SCOPED_TRACE(webhook == alerts_url ? "alerts" : "report");
        auto log = std::make_shared<LogLines>();
        // Attached before the Alerter's worker starts, removed after it
        // stops, even when an assertion returns early.
        struct Attached {
            std::shared_ptr<spdlog::sinks::sink> sink;
            explicit Attached(std::shared_ptr<spdlog::sinks::sink> s)
                : sink(std::move(s)) {
                spdlog::default_logger()->sinks().push_back(sink);
            }
            ~Attached() {
                std::erase(spdlog::default_logger()->sinks(), sink);
            }
            Attached(const Attached&) = delete;
            Attached& operator=(const Attached&) = delete;
        } attached(log);
        auto http = std::make_shared<FakeWebhook>();
        http->failure = error;
        net::AlerterOptions options;
        options.header = "test";
        options.secrets = secrets;
        options.min_gap = std::chrono::milliseconds(0);
        options.close_timeout = std::chrono::milliseconds(50);
        {
            net::Alerter alerter(http, webhook, options);
            const auto sent = alerter.SendNow("report");
            ASSERT_FALSE(sent.has_value());
            EXPECT_FALSE(leaks(sent.error().message)) << sent.error().message;
            EXPECT_TRUE(Contains(sent.error().message, "<secret>"));
            // The worker's own post fails too, and logs the error.
            alerter.Notify("notice");
            EXPECT_TRUE(log->WaitFor("could not post to Discord"));
            alerter.Close();
        }
        EXPECT_FALSE(leaks(log->All())) << log->All();
    }
}

// Characters, not bytes: what Discord's 2000 limit counts.
std::size_t Utf8Length(const std::string& text) {
    return static_cast<std::size_t>(std::ranges::count_if(text, [](char c) {
        return (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    }));
}

// Many runs, split as `report --post` splits them, reach Discord whole, a
// message at a time, each inside Discord's limit.
TEST(RunReport, EveryPartFitsInADiscordMessage) {
    std::vector<db::ReportedRun> runs;
    for (std::int64_t id = 1; id <= 60; ++id) {
        auto run = PaperRun();
        run.run_id = id;
        runs.push_back(run);
    }
    const auto lines = Lines(runs);
    const std::string header = "a-long-config-name: daily P&L report";
    const auto messages =
        reporting::SplitReport(lines, reporting::ReportMessageBudget(header));
    ASSERT_GT(messages.size(), 2u);

    auto http = std::make_shared<FakeWebhook>();
    net::AlerterOptions options;
    options.header = header;
    net::Alerter alerter(http, "https://discord.com/api/webhooks/1/tok",
                         options);
    for (const auto& message : messages) {
        ASSERT_TRUE(alerter.SendNow(message));
    }
    alerter.Close();
    ASSERT_EQ(http->contents.size(), messages.size());
    for (std::size_t i = 0; i < messages.size(); ++i) {
        EXPECT_LE(Utf8Length(http->contents[i]), 2000u);
        EXPECT_EQ(http->contents[i],
                  net::FormatAlertMessage(header, {messages[i]}));
    }
}

// --- the database ---------------------------------------------------------

class RunReportDbTest : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!kestrel::testing::DatabaseConfigured()) {
            GTEST_SKIP() << "KESTREL_TEST_DBNAME not set";
        }
        mStrategy = kestrel::testing::CurrentTestPrefix("run-report");
        auto database = kestrel::testing::ConnectTestDatabase();
        ASSERT_OK(database);
        mDatabase = *database;
        Clean();
    }
    void TearDown() override {
        if (mDatabase) {
            Clean();
        }
    }

    // This test's runs, children first.
    void Clean() {
        for (const char* table : {"fills", "pnl_snapshots"}) {
            EXPECT_TRUE(mDatabase
                            ->Query(std::string("DELETE FROM ") + table +
                                        " WHERE run_id IN (SELECT run_id FROM "
                                        "runs WHERE strategy = $1)",
                                    {mStrategy})
                            .has_value());
        }
        EXPECT_TRUE(mDatabase
                        ->Query("DELETE FROM runs WHERE strategy = $1",
                                {mStrategy})
                        .has_value());
    }

    std::unique_ptr<db::TradeStore> Start(const char* mode,
                                          types::Timestamp started) {
        auto store = db::TradeStore::StartRun(
            mDatabase, {mStrategy, "report-venue", mode, started});
        if (!store) {
            ADD_FAILURE() << store.error().ToString();
            return nullptr;
        }
        return std::move(*store);
    }

    static trading::PnlRow Row(const char* symbol, const char* quantity,
                               const char* mark, const char* realized,
                               const char* unrealized) {
        trading::PnlRow row;
        row.symbol = symbol;
        row.quantity = D(quantity);
        row.average_price = D("100");
        row.mark_price = D(mark);
        row.realized = D(realized);
        row.unrealized = D(unrealized);
        return row;
    }

    static types::Fill FillAt(const char* id, types::Side side,
                              const char* iso) {
        types::Fill f;
        f.fill_id = id;
        f.order_id = std::string("o-") + id;
        f.symbol = "BTC/USD";
        f.side = side;
        f.quantity = D("1");
        f.price = D("100");
        f.fee = D("0.1");
        f.fee_asset = "USD";
        f.time = T(iso);
        return f;
    }

    // This test's runs from the report, by run id.
    std::map<std::int64_t, db::ReportedRun> Report() {
        auto runs = db::LoadReportedRuns(*mDatabase, Options());
        EXPECT_TRUE(runs.has_value()) << runs.error().ToString();
        std::map<std::int64_t, db::ReportedRun> mine;
        for (auto& run : runs.value_or(std::vector<db::ReportedRun>{})) {
            if (run.strategy == mStrategy) {
                mine.emplace(run.run_id, std::move(run));
            }
        }
        return mine;
    }

    std::string mStrategy;
    std::shared_ptr<db::Database> mDatabase;
};

TEST_F(RunReportDbTest, ReadsAGoingRunsPnlFillsAndMarks) {
    auto store = Start("paper", T("2021-05-30T00:00:00Z"));
    ASSERT_TRUE(store);
    const std::vector<trading::PnlRow> first = {
        Row("BTC/USD", "0", "80", "0", "0")};
    const std::vector<trading::PnlRow> day_start = {
        Row("BTC/USD", "1", "110", "-1", "10")};
    // Two USD symbols plus an ETH/BTC symbol: grouped by quote currency.
    const std::vector<trading::PnlRow> latest = {
        Row("BTC/USD", "1", "121", "4", "21"),
        Row("ETH/BTC", "0", "0.06", "0.004", "0"),
        Row("ETH/USD", "0", "50", "1", "-1")};
    ASSERT_OK(store->WritePnl(T("2021-05-30T00:01:00Z"), first));
    ASSERT_OK(store->WritePnl(T("2021-05-31T23:59:00Z"), day_start));
    ASSERT_OK(store->WritePnl(T("2021-06-01T23:30:00Z"), latest));
    // After the report's time: not seen.
    const std::vector<trading::PnlRow> later = {
        Row("BTC/USD", "9", "999", "99", "9")};
    ASSERT_OK(store->WritePnl(T("2021-06-02T01:00:00Z"), later));
    const std::vector<types::Fill> fills = {
        FillAt("before", types::Side::kBuy, "2021-05-31T12:00:00Z"),
        FillAt("a", types::Side::kBuy, "2021-06-01T01:00:00Z"),
        FillAt("b", types::Side::kSell, "2021-06-01T02:00:00Z"),
        FillAt("c", types::Side::kSell, "2021-06-01T03:00:00Z"),
        FillAt("after", types::Side::kSell, "2021-06-02T00:00:01Z")};
    ASSERT_OK(store->WriteFills(fills));

    auto runs = Report();
    ASSERT_EQ(runs.size(), 1u);
    const auto& run = runs.begin()->second;
    EXPECT_EQ(run.run_id, *store->RunId());
    EXPECT_EQ(run.mode, "paper");
    EXPECT_EQ(run.venue, "report-venue");
    EXPECT_EQ(run.started, T("2021-05-30T00:00:00Z"));
    EXPECT_FALSE(run.ended);
    EXPECT_EQ(run.first_snapshot, T("2021-05-30T00:01:00Z"));
    EXPECT_EQ(run.last_snapshot, T("2021-06-01T23:30:00Z"));
    ASSERT_TRUE(run.latest && run.first && run.day_start);
    EXPECT_EQ(run.latest->at("USD").realized, D("5"));
    EXPECT_EQ(run.latest->at("USD").unrealized, D("20"));
    EXPECT_EQ(run.latest->at("BTC").realized, D("0.004"));
    EXPECT_EQ(run.day_start->at("USD").realized, D("-1"));
    EXPECT_EQ(run.day_start->at("USD").unrealized, D("10"));
    EXPECT_EQ(run.first->at("USD").unrealized, D("0"));
    EXPECT_EQ(run.buys, 1u);
    EXPECT_EQ(run.sells, 2u);
    ASSERT_EQ(run.symbols.size(), 3u);
    EXPECT_EQ(run.symbols[0].symbol, "BTC/USD");
    EXPECT_EQ(run.symbols[0].quantity, D("1"));
    EXPECT_EQ(run.symbols[0].mark, D("121"));
    EXPECT_EQ(run.symbols[0].day_start_mark, D("110"));
    EXPECT_EQ(run.symbols[0].first_mark, D("80"));
    EXPECT_FALSE(run.symbols[0].carried_in);  // paper: not loaded
    EXPECT_EQ(run.symbols[2].symbol, "ETH/USD");
    EXPECT_FALSE(run.symbols[2].day_start_mark);
    EXPECT_EQ(run.symbols[2].first_mark, D("50"));

    const auto lines = reporting::FormatRunReport({run}, Options());
    ASSERT_GE(lines.size(), 2u);
    EXPECT_TRUE(Contains(
        lines[1],
        ": day +0.004 BTC (r +0.004 u 0.00); +16.00 USD (r +6.00 u +10.00), "
        "start +0.004 BTC (r +0.004 u 0.00); +25.00 USD (r +5.00 u +20.00), "
        "3 fills (1 buy 2 sell), pos BTC/USD 1"))
        << lines[1];
}

TEST_F(RunReportDbTest, CarriedInLeavesOutTheRunsOwnFillsBeforeItsFirstSnapshot) {
    auto store = Start("live", T("2021-06-01T10:00:00Z"));
    ASSERT_TRUE(store);
    // 0.25 carried in; before its first snapshot a minute in, the run buys 1
    // (0.01 of it taken as the fee) and sells 0.5 (0.005 more as the fee),
    // then sells 0.5 after the snapshot, which does not count.
    auto buy = FillAt("early-buy", types::Side::kBuy, "2021-06-01T10:00:30Z");
    buy.fee = D("0.01");
    buy.fee_asset = "BTC";
    auto early_sell =
        FillAt("early-sell", types::Side::kSell, "2021-06-01T10:00:45Z");
    early_sell.quantity = D("0.5");
    early_sell.fee = D("0.005");
    early_sell.fee_asset = "BTC";
    auto late_sell =
        FillAt("late-sell", types::Side::kSell, "2021-06-01T11:00:00Z");
    late_sell.quantity = D("0.5");
    const std::vector<types::Fill> fills = {buy, early_sell, late_sell};
    ASSERT_OK(store->WriteFills(fills));
    const std::vector<trading::PnlRow> first = {
        Row("BTC/USD", "0.735", "100", "0", "0")};
    const std::vector<trading::PnlRow> latest = {
        Row("BTC/USD", "0.235", "110", "10", "2.4")};
    ASSERT_OK(store->WritePnl(T("2021-06-01T10:01:00Z"), first));
    ASSERT_OK(store->WritePnl(T("2021-06-01T23:30:00Z"), latest));

    auto runs = Report();
    ASSERT_EQ(runs.size(), 1u);
    const auto& run = runs.begin()->second;
    ASSERT_EQ(run.symbols.size(), 1u);
    ASSERT_TRUE(run.symbols[0].carried_in);
    EXPECT_EQ(*run.symbols[0].carried_in, D("0.25"));
    const auto lines = reporting::FormatRunReport({run}, Options());
    ASSERT_GE(lines.size(), 2u);
    EXPECT_TRUE(Contains(lines[1], "pos 0.235 (0.235 carried in)"))
        << lines[1];
}

TEST_F(RunReportDbTest, ARunThatOnlyBoughtBeforeItsFirstSnapshotCarriedNothingIn) {
    auto store = Start("live", T("2021-06-01T10:00:00Z"));
    ASSERT_TRUE(store);
    const std::vector<types::Fill> fills = {
        FillAt("own", types::Side::kBuy, "2021-06-01T10:00:30Z")};
    ASSERT_OK(store->WriteFills(fills));
    const std::vector<trading::PnlRow> held = {
        Row("BTC/USD", "1", "100", "0", "0")};
    ASSERT_OK(store->WritePnl(T("2021-06-01T10:01:00Z"), held));
    ASSERT_OK(store->WritePnl(T("2021-06-01T23:30:00Z"), held));
    auto runs = Report();
    ASSERT_EQ(runs.size(), 1u);
    const auto& run = runs.begin()->second;
    ASSERT_EQ(run.symbols.size(), 1u);
    EXPECT_EQ(run.symbols[0].carried_in, D("0"));
    const auto lines = reporting::FormatRunReport({run}, Options());
    ASSERT_GE(lines.size(), 2u);
    EXPECT_FALSE(Contains(lines[1], "carried in")) << lines[1];
}

TEST_F(RunReportDbTest, ListsStaleAndEndedRunsButNotOldOrFutureOnes) {
    auto stale = Start("live", T("2021-05-31T00:00:00Z"));
    auto silent = Start("live", T("2021-05-31T00:00:00Z"));
    auto ended = Start("paper", T("2021-05-31T00:00:00Z"));
    auto ended_before = Start("paper", T("2021-05-20T00:00:00Z"));
    auto future = Start("paper", T("2021-06-03T00:00:00Z"));
    ASSERT_TRUE(stale && silent && ended && ended_before && future);
    const std::vector rows = {Row("ZEC/USDT", "2", "50", "0.5", "-1")};
    ASSERT_OK(stale->WritePnl(T("2021-06-01T20:00:00Z"), rows));
    ASSERT_OK(ended->WritePnl(T("2021-06-01T12:00:00Z"), rows));
    ASSERT_OK(ended->Finish(T("2021-06-01T12:00:00Z")));
    ASSERT_OK(ended_before->Finish(T("2021-05-31T12:00:00Z")));

    auto runs = Report();
    EXPECT_EQ(runs.size(), 3u);
    EXPECT_FALSE(runs.contains(*ended_before->RunId()));
    EXPECT_FALSE(runs.contains(*future->RunId()));
    ASSERT_TRUE(runs.contains(*stale->RunId()));
    ASSERT_TRUE(runs.contains(*silent->RunId()));
    ASSERT_TRUE(runs.contains(*ended->RunId()));
    EXPECT_EQ(runs[*ended->RunId()].ended, T("2021-06-01T12:00:00Z"));
    EXPECT_FALSE(runs[*silent->RunId()].last_snapshot);

    std::vector<db::ReportedRun> list;
    list.reserve(runs.size());
    for (auto& [id, run] : runs) {
        list.push_back(run);
    }
    const auto lines = reporting::FormatRunReport(list, Options());
    EXPECT_EQ(lines[0],
              "24 h to 2021-06-02 00:00Z: 0 going, 1 ended, 2 stale");
    const auto line_of = [&](std::int64_t id) {
        const std::string prefix = "#" + std::to_string(id) + " ";
        const auto it = std::ranges::find_if(
            lines, [&](const auto& l) { return l.starts_with(prefix); });
        return it == lines.end() ? std::string() : *it;
    };
    EXPECT_TRUE(Contains(line_of(*stale->RunId()),
                         "ZEC/USDT (report-venue live): STALE, no P&L snapshot "
                         "since 2021-06-01 20:00Z (4 h ago)"));
    EXPECT_TRUE(Contains(line_of(*silent->RunId()),
                         "STALE, no P&L snapshot since it started"));
    // Paper ended run starts from t = 0: r = +0.50, u = -1.00, total = -0.50.
    EXPECT_TRUE(Contains(line_of(*ended->RunId()),
                         "ended 2021-06-01 12:00Z: day -0.50 (r +0.50 u "
                         "-1.00)"));
}

TEST_F(RunReportDbTest, ALongSilentRunIsOnlyCounted) {
    auto crashed = Start("paper", T("2021-05-01T00:00:00Z"));
    ASSERT_TRUE(crashed);
    const std::vector<trading::PnlRow> rows = {
        Row("BTC/USD", "1", "120", "3", "20")};
    ASSERT_OK(crashed->WritePnl(T("2021-05-01T00:01:00Z"), rows));
    ASSERT_OK(crashed->WritePnl(T("2021-05-20T00:00:00Z"), rows));
    const std::vector<types::Fill> fills = {
        FillAt("late", types::Side::kBuy, "2021-06-01T06:00:00Z")};
    ASSERT_OK(crashed->WriteFills(fills));

    auto runs = Report();
    ASSERT_EQ(runs.size(), 1u);
    const auto& run = runs.begin()->second;
    // Enough to count it, nothing more was read.
    EXPECT_EQ(run.last_snapshot, T("2021-05-20T00:00:00Z"));
    EXPECT_FALSE(run.latest);
    EXPECT_FALSE(run.first);
    EXPECT_TRUE(run.symbols.empty());
    EXPECT_EQ(run.buys + run.sells, 0u);
    const auto lines = reporting::FormatRunReport({run}, Options());
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1], "1 run never ended and silent over 7 days: #" +
                            std::to_string(*crashed->RunId()));
}

}  // namespace
