#include "kestrel/backtest/sweep.hpp"

#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "kestrel/config/configuration.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/types/market_hours.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using backtest::AggregateWalkForward;
using backtest::BacktestOptions;
using backtest::BetterSweepRun;
using backtest::BuildSweepGrid;
using backtest::BuildWalkForwardFolds;
using backtest::CheckSweepFillOptions;
using backtest::FormatSweepReport;
using backtest::FormatWalkForwardReport;
using backtest::LoadReplayData;
using backtest::ParseSweepDuration;
using backtest::ParseSweepSpec;
using backtest::ParseWalkForwardSpec;
using backtest::RankSweepRuns;
using backtest::ReplayDataSource;
using backtest::RunBacktest;
using backtest::RunSweep;
using backtest::RunWalkForward;
using backtest::SweepRun;
using backtest::ValidateSweepGrid;
using kestrel::testing::D;
using types::Decimal;
using types::ErrorCategory;
using types::Timeframe;

types::Timestamp Sec(std::int64_t s) { return types::FromEpochSeconds(s); }
types::Timestamp Hour(int h) { return Sec(std::int64_t{h} * 3600); }
types::Timestamp Day(int d) {
    // 2026-01-01T00:00:00Z + d days
    constexpr std::int64_t kJan1_2026 = 1767225600;
    return Sec(kJan1_2026 + std::int64_t{d} * 86400);
}

types::Result<config::BinanceUSConfiguration> ParseConfig(
    std::string_view toml) {
    return config::BinanceUSConfiguration::Parse(toml, config::LoadOptions{});
}

class CountingDataSource final : public data::DataSource {
   public:
    void SetBars(const types::Symbol& symbol, Timeframe tf,
                 std::vector<types::Bar> bars) {
        mBars[{symbol, tf}] = std::move(bars);
    }
    void SetInfo(const types::SymbolInfo& info) { mInfo[info.symbol] = info; }

    std::size_t GetBarsCalls() const { return mGetBarsCalls; }
    std::size_t GetInfoCalls() const { return mGetInfoCalls; }

    std::string_view Name() const override { return "fake"; }

    types::Result<std::vector<types::Bar>> GetBars(
        const types::Symbol& symbol, Timeframe timeframe,
        types::Timestamp start, types::Timestamp end) override {
        ++mGetBarsCalls;
        std::vector<types::Bar> out;
        auto it = mBars.find({symbol, timeframe});
        if (it == mBars.end()) {
            return out;
        }
        for (const types::Bar& b : it->second) {
            if (b.open_time >= start && b.open_time < end) {
                out.push_back(b);
            }
        }
        return out;
    }

    types::Result<std::unique_ptr<data::Subscription>> StreamQuotes(
        const std::vector<std::string>&, data::QuoteCallback) override {
        return types::MakeError(ErrorCategory::kUnsupported, "unused");
    }

    types::Result<std::unique_ptr<data::Subscription>> StreamBars(
        const std::vector<std::string>&, Timeframe,
        data::BarCallback) override {
        return types::MakeError(ErrorCategory::kUnsupported, "unused");
    }

    types::Result<types::SymbolInfo> GetSymbolInfo(
        const types::Symbol& symbol) override {
        ++mGetInfoCalls;
        auto it = mInfo.find(symbol);
        if (it == mInfo.end()) {
            return types::MakeError(ErrorCategory::kNotFound, "unknown");
        }
        return it->second;
    }

   private:
    std::map<std::pair<types::Symbol, Timeframe>, std::vector<types::Bar>>
        mBars;
    std::map<types::Symbol, types::SymbolInfo> mInfo;
    std::size_t mGetBarsCalls = 0;
    std::size_t mGetInfoCalls = 0;
};

types::Quote MakeQuote(const char* sym, std::int64_t seq, types::Timestamp t,
                       const char* bid, const char* ask,
                       const char* last = nullptr,
                       const char* last_size = nullptr,
                       std::optional<types::Side> taker = std::nullopt) {
    types::Quote q;
    q.symbol = sym;
    q.venue = "binanceus";
    q.seq = seq;
    q.exchange_time = t;
    q.received_time = t;
    q.bid = D(bid);
    q.ask = D(ask);
    if (last) {
        q.last = D(last);
    }
    if (last_size) {
        q.last_size = D(last_size);
    }
    q.last_taker_side = taker;
    return q;
}

TEST(SweepTest, ParsesScalarAndArraySweepSpecs) {
    auto scalar = ParseSweepSpec("half_spread_bps=2,3,4,6");
    ASSERT_OK(scalar);
    EXPECT_EQ(scalar->key, "half_spread_bps");
    ASSERT_EQ(scalar->values.size(), 4u);
    EXPECT_EQ(scalar->values[0].value, "2");
    EXPECT_EQ(scalar->values[0].label, "2");
    EXPECT_EQ(scalar->values[3].value, "6");

    auto arrays = ParseSweepSpec("lookbacks=[5, 10, 20], [20,55]");
    ASSERT_OK(arrays);
    EXPECT_EQ(arrays->key, "lookbacks");
    ASSERT_EQ(arrays->values.size(), 2u);
    EXPECT_EQ(arrays->values[0].value, "5,10,20");
    EXPECT_EQ(arrays->values[0].label, "[5,10,20]");
    EXPECT_EQ(arrays->values[1].value, "20,55");
    EXPECT_EQ(arrays->values[1].label, "[20,55]");
}

TEST(SweepTest, RejectsMalformedAndDuplicateSweepSpecs) {
    for (const char* bad :
         {"", "no_equals", "=1,2", "bad key=1,2", "k=", "k=   ", "k=1,",
          "k=,1", "k=1,,2", "k=1 2,3", "k=[]", "k=[1,]", "k=[,1]", "k=[1,,2]",
          "k=[1", "k=1]", "k=[[1,2]]", "k=[1,2]x", "k=[1 2,3]", "k=2,4,2",
          "k=[5,10],[5, 10]"}) {
        auto parsed = ParseSweepSpec(bad);
        ASSERT_FALSE(parsed) << "expected failure for: " << bad;
        EXPECT_EQ(parsed.error().category, ErrorCategory::kInvalidArgument);
    }
}

TEST(SweepTest, ExpandsCartesianGridInRowMajorOrderAndRejectsDuplicates) {
    config::StrategyParams base = {{"symbol", "BTC/USD"},
                                   {"quantity", "0.5"},
                                   {"fast_period", "99"}};
    const std::vector<std::string> specs = {"fast_period=2,4",
                                            "slow_period=10,20"};
    auto grid = BuildSweepGrid(specs, base);
    ASSERT_OK(grid);
    EXPECT_EQ(grid->keys, (std::vector<std::string>{"fast_period",
                                                    "slow_period"}));
    ASSERT_EQ(grid->candidates.size(), 4u);

    EXPECT_EQ(grid->candidates[0].description, "fast_period=2, slow_period=10");
    EXPECT_EQ(grid->candidates[0].params.at("fast_period"), "2");
    EXPECT_EQ(grid->candidates[0].params.at("slow_period"), "10");
    EXPECT_EQ(grid->candidates[0].params.at("symbol"), "BTC/USD");

    EXPECT_EQ(grid->candidates[1].description, "fast_period=2, slow_period=20");
    EXPECT_EQ(grid->candidates[2].description, "fast_period=4, slow_period=10");
    EXPECT_EQ(grid->candidates[3].description, "fast_period=4, slow_period=20");

    auto empty = BuildSweepGrid({}, base);
    ASSERT_FALSE(empty);
    EXPECT_EQ(empty.error().category, ErrorCategory::kInvalidArgument);

    const std::vector<std::string> dup = {"fast_period=2,4",
                                          "fast_period=5,8"};
    auto dup_res = BuildSweepGrid(dup, base);
    ASSERT_FALSE(dup_res);
    EXPECT_EQ(dup_res.error().category, ErrorCategory::kInvalidArgument);

    // 11^4 = 14641 > kMaxSweepCandidates (10000).
    const std::vector<std::string> huge = {
        "a=1,2,3,4,5,6,7,8,9,10,11", "b=1,2,3,4,5,6,7,8,9,10,11",
        "c=1,2,3,4,5,6,7,8,9,10,11", "d=1,2,3,4,5,6,7,8,9,10,11"};
    auto huge_res = BuildSweepGrid(huge, base);
    ASSERT_FALSE(huge_res);
    EXPECT_EQ(huge_res.error().category, ErrorCategory::kInvalidArgument);
}

TEST(SweepTest, ValidatesCandidatesUpFrontIncludingUnknownKeysAndArrays) {
    auto cfg = ParseConfig(R"(
[general]
provider = "binanceus"
mode = "paper"
symbols = ["BTC/USD", "ETH/USD"]

[strategy]
symbol = "BTC/USD"
quantity = "0.25"
slow_period = 20
)");
    ASSERT_OK(cfg);

    const auto make_ma = [&](const config::StrategyParams& params) {
        return CreateStrategy("ma_crossover", *cfg, params);
    };

    // Unknown swept parameter fails up front instead of running defaults.
    auto bad_key_grid =
        BuildSweepGrid(std::vector<std::string>{"typo_param=1,2"},
                       cfg->GetStrategyParams());
    ASSERT_OK(bad_key_grid);
    auto bad_key = ValidateSweepGrid(*bad_key_grid, make_ma);
    ASSERT_FALSE(bad_key);
    EXPECT_EQ(bad_key.error().category, ErrorCategory::kInvalidArgument);
    EXPECT_NE(bad_key.error().message.find("typo_param"), std::string::npos);

    // Cross-parameter failure on second candidate names that combination.
    auto bad_combo_grid =
        BuildSweepGrid(std::vector<std::string>{"fast_period=5,25"},
                       cfg->GetStrategyParams());
    ASSERT_OK(bad_combo_grid);
    auto bad_combo = ValidateSweepGrid(*bad_combo_grid, make_ma);
    ASSERT_FALSE(bad_combo);
    EXPECT_EQ(bad_combo.error().category, ErrorCategory::kInvalidArgument);
    EXPECT_NE(bad_combo.error().message.find("fast_period=25"),
              std::string::npos);

    // Calendar timeframe in sweep is refused up front with kUnsupported.
    auto cal_grid =
        BuildSweepGrid(std::vector<std::string>{"timeframe=1h,1M"},
                       cfg->GetStrategyParams());
    ASSERT_OK(cal_grid);
    auto cal_val = ValidateSweepGrid(*cal_grid, make_ma);
    ASSERT_FALSE(cal_val);
    EXPECT_EQ(cal_val.error().category, ErrorCategory::kUnsupported);

    // Fill timeframe coarser than one swept timeframe is refused up front.
    auto tf_grid =
        BuildSweepGrid(std::vector<std::string>{"timeframe=15m,1h"},
                       cfg->GetStrategyParams());
    ASSERT_OK(tf_grid);
    auto bad_fill_tf = ValidateSweepGrid(*tf_grid, make_ma, Timeframe::kM30);
    ASSERT_FALSE(bad_fill_tf);
    EXPECT_EQ(bad_fill_tf.error().category, ErrorCategory::kInvalidArgument);

    // Closing-market check catches daily candidate under --fill-delay even when
    // another candidate uses intraday bars.
    auto hours_grid =
        BuildSweepGrid(std::vector<std::string>{"timeframe=1h,1d"},
                       cfg->GetStrategyParams());
    ASSERT_OK(hours_grid);
    auto pre_hours = ValidateSweepGrid(*hours_grid, make_ma, Timeframe::kM15,
                                       std::chrono::minutes(15), false);
    ASSERT_OK(pre_hours);
    const types::MarketHours equity_hours(
        std::make_shared<const types::UsEquityCalendar>(), false);
    auto post_hours = CheckSweepFillOptions(
        *hours_grid, pre_hours->candidate_needs, Timeframe::kM15,
        std::chrono::minutes(15), false, &equity_hours);
    ASSERT_FALSE(post_hours);
    EXPECT_EQ(post_hours.error().category, ErrorCategory::kInvalidArgument);
    EXPECT_NE(post_hours.error().message.find("timeframe=1d"),
              std::string::npos);

    // Array-valued lookbacks sweep builds trend_ensemble cleanly: warmup_bars
    // is max(3 * longest, vol_bars + 1) + 1 -> 61 for [5,10,20] and 91 for
    // [10,30], so the merged warmup is 91.
    auto te_cfg = ParseConfig(R"(
[general]
provider = "binanceus"
mode = "paper"
symbols = ["BTC/USD", "ETH/USD"]

[strategy]
vol_bars = 10
)");
    ASSERT_OK(te_cfg);
    auto te_grid = BuildSweepGrid(
        std::vector<std::string>{"lookbacks=[5,10,20],[10,30]"},
        te_cfg->GetStrategyParams());
    ASSERT_OK(te_grid);
    auto te_val = ValidateSweepGrid(
        *te_grid, [&](const config::StrategyParams& params) {
            return CreateStrategy("trend_ensemble", *te_cfg, params);
        });
    ASSERT_OK(te_val);
    EXPECT_EQ(te_val->merged_needs.warmup_bars, 91u);
}

TEST(SweepTest, MergesRequirementsAndLoadsReplayDataOnce) {
    auto cfg = ParseConfig(R"(
[general]
provider = "binanceus"
mode = "paper"
symbols = ["BTC/USD", "ETH/USD"]

[strategy]
quantity = "0.1"
fast_period = 2
)");
    ASSERT_OK(cfg);

    const std::vector<std::string> specs = {"symbol=BTC/USD,ETH/USD",
                                            "timeframe=1h,4h",
                                            "slow_period=4,8"};
    auto grid = BuildSweepGrid(specs, cfg->GetStrategyParams());
    ASSERT_OK(grid);
    ASSERT_EQ(grid->candidates.size(), 8u);

    const auto make = [&](const config::StrategyParams& params) {
        return CreateStrategy("ma_crossover", *cfg, params);
    };
    auto validated = ValidateSweepGrid(*grid, make, Timeframe::kM15);
    ASSERT_OK(validated);
    EXPECT_EQ(validated->merged_needs.symbols,
              (std::vector<types::Symbol>{"BTC/USD", "ETH/USD"}));
    EXPECT_EQ(validated->merged_needs.bar_timeframes,
              (std::vector<Timeframe>{Timeframe::kH1, Timeframe::kH4,
                                      Timeframe::kM15}));
    // MaCrossover keeps slow_period + 1 bars to detect the cross (8 + 1 = 9).
    EXPECT_EQ(validated->merged_needs.warmup_bars, 9u);
    EXPECT_FALSE(validated->merged_needs.quotes);

    CountingDataSource source;
    source.SetInfo(
        {"BTC/USD", D("0.01"), D("0.00000001"), D("0.0001"), Decimal()});
    source.SetInfo(
        {"ETH/USD", D("0.01"), D("0.00000001"), D("0.0001"), Decimal()});

    const types::Timestamp from = Day(10);
    const types::Timestamp to = Day(12);
    for (const char* sym : {"BTC/USD", "ETH/USD"}) {
        for (const auto& [tf, step_s] :
             std::vector<std::pair<Timeframe, int>>{{Timeframe::kM15, 900},
                                                    {Timeframe::kH1, 3600},
                                                    {Timeframe::kH4, 14400}}) {
            std::vector<types::Bar> bars;
            for (types::Timestamp t = Day(0); t < to;
                 t += std::chrono::seconds(step_s)) {
                types::Bar b;
                b.open_time = t;
                b.open = b.high = b.low = b.close = D("100");
                bars.push_back(b);
            }
            source.SetBars(sym, tf, std::move(bars));
        }
    }

    auto replay = LoadReplayData(source, validated->merged_needs, from, to);
    ASSERT_OK(replay);
    // 2 symbols -> 2 GetSymbolInfo calls, 2 * 3 = 6 GetBars calls (not 8 runs).
    EXPECT_EQ(source.GetInfoCalls(), 2u);
    EXPECT_EQ(source.GetBarsCalls(), 6u);

    BacktestOptions opts;
    opts.start = from;
    opts.end = to;
    opts.fill_timeframe = Timeframe::kM15;
    auto sweep = RunSweep(*replay, std::move(*grid), make, opts);
    ASSERT_OK(sweep);
    EXPECT_EQ(sweep->runs.size(), 8u);
    EXPECT_EQ(source.GetInfoCalls(), 2u);
    EXPECT_EQ(source.GetBarsCalls(), 6u);
}

TEST(SweepTest, MarketMakerSweepMatchesStandaloneAndRanksByVsHoldWithMarkouts) {
    auto cfg = ParseConfig(R"(
[general]
provider = "binanceus"
mode = "paper"
symbols = ["ZEC/USDT"]

[paper]
initial_balances = { USDT = "10000", ZEC = "2" }
maker_fee_bps = 0
taker_fee_bps = 0
slippage_bps = 0
limit_fill_model = "cross"
default_quote_asset = "USDT"

[strategy]
symbol = "ZEC/USDT"
quantity = "1"
max_inventory = "4"
requote_bps = "0.5"
)");
    ASSERT_OK(cfg);

    // Quote trajectory:
    //   t=0s:   bid=999.90 ask=1000.10 (mid 1000.00; start equity 12000.00).
    //           10 bps quotes 999.00 / 1001.00; 80 bps quotes 992.00 / 1008.00.
    //   t=1s:   bid=1001.00 ask=1001.20 (mid 1001.10).
    //           10 bps sells 1 ZEC @ 1001.00 and requotes sell to 1002.11;
    //           80 bps requotes sell to 1009.11.
    //   t=5s:   bid=1010.00 ask=1010.20 (mid 1010.10).
    //           10 bps sells 1 ZEC @ 1002.11 and requotes buy to 1009.09;
    //           80 bps sells 1 ZEC @ 1009.11.
    //   t=15s..310s: bid=1005.90 ask=1006.10 (mid 1006.00; hold 12012.00).
    //           10 bps buys 1 ZEC @ 1009.09 (end 12000.02: positive raw return,
    //           -11.98 vs hold); 80 bps holds 1 ZEC + 11009.11 USDT (end
    //           12015.11: +3.11 vs hold); 5000 bps never fills (0 vs hold).
    const types::Timestamp t0 = Sec(1'000'000);
    std::vector<types::Quote> quotes = {
        MakeQuote("ZEC/USDT", 1, t0, "999.90", "1000.10"),
        MakeQuote("ZEC/USDT", 2, t0 + std::chrono::seconds(1), "1001.00",
                  "1001.20"),
        MakeQuote("ZEC/USDT", 3, t0 + std::chrono::seconds(5), "1010.00",
                  "1010.20"),
        MakeQuote("ZEC/USDT", 4, t0 + std::chrono::seconds(15), "1005.90",
                  "1006.10"),
        MakeQuote("ZEC/USDT", 5, t0 + std::chrono::seconds(70), "1005.90",
                  "1006.10"),
        MakeQuote("ZEC/USDT", 6, t0 + std::chrono::seconds(310), "1005.90",
                  "1006.10"),
    };

    auto data = std::make_shared<ReplayDataSource>();
    data->SetSymbolInfo(
        {"ZEC/USDT", D("0.01"), D("0.001"), D("0.001"), Decimal()});
    data->AddQuotes("ZEC/USDT", std::move(quotes));

    const std::vector<std::string> specs = {"half_spread_bps=10,80,5000"};
    auto grid = BuildSweepGrid(specs, cfg->GetStrategyParams());
    ASSERT_OK(grid);

    const auto make = [&](const config::StrategyParams& params) {
        return CreateStrategy("market_maker", *cfg, params);
    };
    BacktestOptions opts;
    opts.paper = cfg->GetPaperOptions();
    opts.start = t0;
    opts.end = t0 + std::chrono::seconds(320);

    auto sweep = RunSweep(data, *grid, make, opts);
    ASSERT_OK(sweep);
    ASSERT_EQ(sweep->runs.size(), 3u);

    // Every candidate matches standalone RunBacktest bit-for-bit, with curve
    // sampling muted to 2 endpoints.
    for (std::size_t i = 0; i < grid->candidates.size(); ++i) {
        BacktestOptions single_opts = opts;
        single_opts.equity_interval = std::chrono::milliseconds::zero();
        auto strategy = make(grid->candidates[i].params);
        ASSERT_OK(strategy);
        auto single = RunBacktest(data, std::move(*strategy), single_opts);
        ASSERT_OK(single);
        ASSERT_OK(single->summary);

        const SweepRun& sr = sweep->runs[i];
        EXPECT_EQ(sr.summary.curve.size(), 2u);
        EXPECT_EQ(sr.summary.end_equity, single->summary->end_equity);
        EXPECT_EQ(sr.summary.hold_equity, single->summary->hold_equity);
        EXPECT_EQ(sr.vs_hold,
                  single->summary->end_equity - single->summary->hold_equity);
        EXPECT_EQ(sr.summary.fills, single->summary->fills);
        ASSERT_EQ(sr.summary.markouts.size(),
                  single->summary->markouts.size());
        for (std::size_t m = 0; m < sr.summary.markouts.size(); ++m) {
            EXPECT_EQ(sr.summary.markouts[m].bps,
                      single->summary->markouts[m].bps);
            EXPECT_EQ(sr.summary.markouts[m].fills,
                      single->summary->markouts[m].fills);
        }
    }

    // 10 bps has positive raw return (from ZEC drift) yet negative vs hold;
    // 80 bps has positive vs hold; 5000 bps has 0 fills (vs hold == 0).
    EXPECT_GT(sweep->runs[0].summary.return_fraction, Decimal());
    EXPECT_LT(sweep->runs[0].vs_hold, Decimal());
    EXPECT_GT(sweep->runs[1].vs_hold, Decimal());
    EXPECT_EQ(sweep->runs[2].summary.fills, 0u);
    EXPECT_EQ(sweep->runs[2].vs_hold, Decimal());

    // Ranked: 80 bps (+vs hold) > 5000 bps (0 vs hold) > 10 bps (-vs hold).
    EXPECT_EQ(sweep->ranked, (std::vector<std::size_t>{1, 2, 0}));
    EXPECT_EQ(sweep->best_index, 1u);

    std::ostringstream report;
    FormatSweepReport(report, "market_maker", *sweep);
    const std::string text = report.str();
    EXPECT_NE(text.find("sweep market_maker (3 runs, USDT)"),
              std::string::npos);
    EXPECT_NE(text.find("half_spread_bps"), std::string::npos);
    EXPECT_NE(text.find("vs hold"), std::string::npos);
    EXPECT_NE(text.find("0s"), std::string::npos);
    EXPECT_NE(text.find("1s"), std::string::npos);
    EXPECT_NE(text.find("10s"), std::string::npos);
    EXPECT_NE(text.find("1m"), std::string::npos);
    EXPECT_NE(text.find("5m"), std::string::npos);
    EXPECT_NE(text.find("end"), std::string::npos);
    EXPECT_NE(text.find("best (vs hold): half_spread_bps=80"),
              std::string::npos);

    // No line in formatted report has trailing spaces.
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        ASSERT_FALSE(line.empty());
        EXPECT_NE(line.back(), ' ') << "trailing space on line: " << line;
    }
}

SweepRun SyntheticRun(std::size_t index, const char* vs_hold,
                      const char* dd_frac, std::size_t fills,
                      const char* quote = "USD",
                      const char* start_eq = "1000") {
    SweepRun r;
    r.index = index;
    r.vs_hold = D(vs_hold);
    r.summary.quote_asset = quote;
    r.summary.start_equity = D(start_eq);
    r.summary.hold_equity = D(start_eq);
    r.summary.end_equity = r.summary.hold_equity + r.vs_hold;
    r.summary.max_drawdown_fraction = D(dd_frac);
    r.summary.max_drawdown = r.summary.start_equity * D(dd_frac);
    r.summary.fills = fills;
    return r;
}

TEST(SweepTest, TieBreakingPrefersActiveRunsLowerDrawdownAndEarlierIndex) {
    // 0: vs_hold=0, 0 fills, dd=0
    // 1: vs_hold=0, 4 fills, dd=0.05 (beats 0 because active > 0-fill!)
    // 2: vs_hold=0, 4 fills, dd=0.02 (beats 1 on lower drawdown)
    // 3: vs_hold=0, 2 fills, dd=0.02 (loses to 2 on earlier grid index)
    std::vector<SweepRun> runs = {
        SyntheticRun(0, "0", "0", 0),
        SyntheticRun(1, "0", "0.05", 4),
        SyntheticRun(2, "0", "0.02", 4),
        SyntheticRun(3, "0", "0.02", 2),
    };
    EXPECT_EQ(RankSweepRuns(runs), (std::vector<std::size_t>{2, 3, 1, 0}));

    // Reflexivity check for strict weak ordering.
    for (const SweepRun& r : runs) {
        EXPECT_FALSE(BetterSweepRun(r, r));
    }

    // Mixed quote assets compare excess return over hold: +50 on 500 (+10%)
    // beats +80 on 1000 (+8%) when shared_quote is false.
    const SweepRun usd = SyntheticRun(0, "80", "0.01", 2, "USD", "1000");
    const SweepRun eur = SyntheticRun(1, "50", "0.01", 2, "EUR", "500");
    EXPECT_TRUE(BetterSweepRun(eur, usd, /*shared_quote=*/false));
    EXPECT_FALSE(BetterSweepRun(usd, eur, /*shared_quote=*/false));
    EXPECT_EQ(RankSweepRuns(std::vector<SweepRun>{usd, eur}),
              (std::vector<std::size_t>{1, 0}));
}

void VerifyStrictWeakOrder(std::span<const SweepRun> items, bool shared_quote) {
    for (std::size_t i = 0; i < items.size(); ++i) {
        EXPECT_FALSE(BetterSweepRun(items[i], items[i], shared_quote));
        for (std::size_t j = 0; j < items.size(); ++j) {
            const bool ij = BetterSweepRun(items[i], items[j], shared_quote);
            const bool ji = BetterSweepRun(items[j], items[i], shared_quote);
            EXPECT_FALSE(ij && ji);
            for (std::size_t k = 0; k < items.size(); ++k) {
                const bool jk =
                    BetterSweepRun(items[j], items[k], shared_quote);
                const bool ik =
                    BetterSweepRun(items[i], items[k], shared_quote);
                if (ij && jk) {
                    EXPECT_TRUE(ik)
                        << "transitivity broken for (" << i << ", " << j
                        << ", " << k << ')';
                }
            }
        }
    }
}

TEST(SweepTest, StrictWeakOrderingHoldsAcrossMixedQuoteTriples) {
    // Primary-metric triple that cycled under pairwise same_quote:
    //   A: USD, start 1000, vs_hold +100 (+10.0%)
    //   B: USD, start 2000, vs_hold +150 (+7.5%)
    //   C: EUR, start 1000, vs_hold +90  (+9.0%)
    // Under shared_quote = false, rank is strictly A (+10%) > C (+9%) > B.
    const std::vector<SweepRun> primary = {
        SyntheticRun(0, "100", "0.01", 2, "USD", "1000"),
        SyntheticRun(1, "150", "0.01", 2, "USD", "2000"),
        SyntheticRun(2, "90", "0.01", 2, "EUR", "1000"),
    };
    VerifyStrictWeakOrder(primary, /*shared_quote=*/false);
    VerifyStrictWeakOrder(primary, /*shared_quote=*/true);
    EXPECT_EQ(RankSweepRuns(primary), (std::vector<std::size_t>{0, 2, 1}));

    // Drawdown tie-breaker triple that cycled under pairwise same_quote:
    // tied on excess=0, fills=1, dd_frac=0.05, with A(USD, dd=100, idx=0),
    // B(EUR, dd=50, idx=1), C(USD, dd=50, idx=2).
    SweepRun a = SyntheticRun(0, "0", "0.05", 1, "USD", "2000");
    SweepRun b = SyntheticRun(1, "0", "0.05", 1, "EUR", "1000");
    SweepRun c = SyntheticRun(2, "0", "0.05", 1, "USD", "1000");
    const std::vector<SweepRun> dd_tie = {a, b, c};
    VerifyStrictWeakOrder(dd_tie, /*shared_quote=*/false);
    VerifyStrictWeakOrder(dd_tie, /*shared_quote=*/true);
    EXPECT_EQ(RankSweepRuns(dd_tie), (std::vector<std::size_t>{0, 1, 2}));
}

TEST(SweepTest, ParsesDurationsAndWalkForwardWindows) {
    for (const auto& [text, expected] :
         std::vector<std::pair<const char*, std::chrono::milliseconds>>{
             {"30s", std::chrono::seconds(30)},
             {"15m", std::chrono::minutes(15)},
             {"4h", std::chrono::hours(4)},
             {"7d", std::chrono::days(7)},
             {"2w", std::chrono::days(14)},
         }) {
        auto parsed = ParseSweepDuration(text);
        ASSERT_OK(parsed);
        EXPECT_EQ(*parsed, expected);
    }

    for (const char* bad :
         {"", "d", "0d", "-1d", "+1d", "10", "1M", "1y", "1d ", "999999999d"}) {
        auto d = ParseSweepDuration(bad);
        ASSERT_FALSE(d) << "expected failure for: " << bad;
        EXPECT_EQ(d.error().category, ErrorCategory::kInvalidArgument);
    }

    auto wf = ParseWalkForwardSpec("7d:1d");
    ASSERT_OK(wf);
    EXPECT_EQ(wf->train, std::chrono::days(7));
    EXPECT_EQ(wf->test, std::chrono::days(1));
    EXPECT_EQ(wf->train_label, "7d");
    EXPECT_EQ(wf->test_label, "1d");

    for (const char* bad : {"1d", ":1d", "1d:", "1d:1d:1d", "1M:1d", "1d:0h"}) {
        auto res = ParseWalkForwardSpec(bad);
        ASSERT_FALSE(res) << "expected failure for: " << bad;
        EXPECT_EQ(res.error().category, ErrorCategory::kInvalidArgument);
    }

    auto folds = BuildWalkForwardFolds(Day(0), Day(10), *wf);
    ASSERT_OK(folds);
    ASSERT_EQ(folds->size(), 3u);
    EXPECT_EQ((*folds)[0].train_start, Day(0));
    EXPECT_EQ((*folds)[0].train_end, Day(7));
    EXPECT_EQ((*folds)[0].test_start, Day(7));
    EXPECT_EQ((*folds)[0].test_end, Day(8));
    EXPECT_EQ((*folds)[2].train_start, Day(2));
    EXPECT_EQ((*folds)[2].test_end, Day(10));

    auto too_short = BuildWalkForwardFolds(Day(0), Day(7), *wf);
    ASSERT_FALSE(too_short);
    EXPECT_EQ(too_short.error().category, ErrorCategory::kInvalidArgument);

    // Exceeding kMaxWalkForwardFolds (10000) is refused before allocating.
    auto fine = ParseWalkForwardSpec("1d:1s");
    ASSERT_OK(fine);
    auto too_many = BuildWalkForwardFolds(Day(0), Day(3), *fine);
    ASSERT_FALSE(too_many);
    EXPECT_EQ(too_many.error().category, ErrorCategory::kInvalidArgument);

    // CheckSweepFillOptions rejects mismatched candidate_needs count.
    auto one_grid = BuildSweepGrid(std::vector<std::string>{"k=1,2"}, {});
    ASSERT_OK(one_grid);
    std::vector<strategy::Requirements> wrong_size(1);
    auto mismatch = CheckSweepFillOptions(*one_grid, wrong_size, std::nullopt,
                                          std::chrono::milliseconds::zero(),
                                          false, nullptr);
    ASSERT_FALSE(mismatch);
    EXPECT_EQ(mismatch.error().category, ErrorCategory::kInvalidArgument);
}

// Toy strategy parameterized by `mode = "bull" | "flat"` to verify per-fold
// tuning, warmup across windows, and out-of-sample aggregation:
//   - needs warmup_bars = 2 on 1h bars
//   - "bull": buys 1 unit at first bar of window if warmup bars exist, holds
//   - "flat": never trades (0 fills, vs_hold == 0)
class RegimeToyStrategy final : public strategy::Strategy {
   public:
    explicit RegimeToyStrategy(bool trade) : mTrade(trade) {}
    std::string_view Name() const override { return "toy"; }
    strategy::Requirements Needs() const override {
        strategy::Requirements r;
        r.symbols = {"BTC/USD"};
        r.bar_timeframes = {Timeframe::kH1};
        r.warmup_bars = 2;
        return r;
    }
    void OnBar(strategy::Context& ctx, const types::Symbol& symbol,
               Timeframe tf, const types::Bar&) override {
        if (!mTrade || mBought) {
            return;
        }
        // Requires warmup from earlier bars in the single ReplayDataSource!
        if (ctx.Bars(symbol, tf).size() < 2) {
            return;
        }
        types::OrderRequest req;
        req.symbol = symbol;
        req.side = types::Side::kBuy;
        req.type = types::OrderType::kMarket;
        req.quantity = D("1");
        if (ctx.Venue().PlaceOrder(req)) {
            mBought = true;
        }
    }

   private:
    bool mTrade = false;
    bool mBought = false;
};

TEST(SweepTest, WalkForwardTunesPerFoldReusesWarmupAndAggregatesOutOfSample) {
    // Hourly bars over 4 hours per fold (`train = 4h`, `test = 4h`), plus 2
    // warmup bars before Hour(2):
    //   Warmup: Hour(0)..Hour(2) @ 100
    //   Window A [Hour(2), Hour(6)): rises 100 -> 120 ("bull" makes +20 > 0,
    //                                so Fold 1 train chooses mode=bull!)
    //   Window B [Hour(6), Hour(10)): falls 120 -> 90 (Fold 1 tests mode=bull
    //                                 out-of-sample and loses; Fold 2 trains
    //                                 here and chooses mode=flat with 0 > -30!)
    //   Window C [Hour(10), Hour(14)): falls 90 -> 70 (Fold 2 tests mode=flat
    //                                  out-of-sample -> 0 loss!)
    //   Trailing Hour(14)..Hour(15): 1h unused tail (< 4h test window).
    auto data = std::make_shared<ReplayDataSource>();
    data->SetSymbolInfo(
        {"BTC/USD", D("0.01"), D("0.0001"), D("0.0001"), Decimal()});

    const std::vector<const char*> prices = {
        "100", "100",                  // warmup: h0, h1
        "100", "100", "110", "120",    // Window A: h2..h5 (buys @ h3 open 100)
        "120", "120", "105", "90",     // Window B: h6..h9 (buys @ h7 open 120)
        "90",  "90",  "80",  "70",     // Window C: h10..h13
        "70"                           // trailing h14
    };
    std::vector<types::Bar> bars;
    for (std::size_t i = 0; i < prices.size(); ++i) {
        types::Bar b;
        b.open_time = Hour(static_cast<int>(i));
        b.open = b.high = b.low = b.close = D(prices[i]);
        bars.push_back(b);
    }
    data->AddBars("BTC/USD", Timeframe::kH1, std::move(bars));

    auto grid = BuildSweepGrid(std::vector<std::string>{"mode=bull,flat"}, {});
    ASSERT_OK(grid);
    auto wf_spec = ParseWalkForwardSpec("4h:4h");
    ASSERT_OK(wf_spec);

    const auto make = [](const config::StrategyParams& params)
        -> types::Result<std::unique_ptr<strategy::Strategy>> {
        const auto it = params.find("mode");
        if (it == params.end()) {
            return types::MakeError(ErrorCategory::kInvalidArgument,
                                    "missing mode");
        }
        return std::make_unique<RegimeToyStrategy>(it->second == "bull");
    };

    BacktestOptions opts;
    opts.paper.initial_balances = {{"USD", D("1000")}};
    opts.paper.maker_fee_rate = D("0");
    opts.paper.taker_fee_rate = D("0");
    opts.paper.slippage = D("0");
    opts.start = Hour(2);
    opts.end = Hour(15);

    auto wf = RunWalkForward(data, *grid, *wf_spec, make, opts);
    ASSERT_OK(wf);
    ASSERT_EQ(wf->folds.size(), 2u);

    // Fold 1: trained on [h2, h6) -> chose bull (+20 vs 0); tested on [h6, h10)
    // where bull bought 1 @ 120 and closed @ 90 -> -30 vs hold (-3%).
    EXPECT_EQ(wf->folds[0].chosen_index, 0u);
    EXPECT_EQ(wf->folds[0].train_runs[0].vs_hold, D("20"));
    EXPECT_EQ(wf->folds[0].test_run.vs_hold, D("-30"));
    EXPECT_EQ(wf->folds[0].test_run.summary.fills, 1u);

    // Fold 2: trained on [h6, h10) -> bull made -30, flat made 0 -> chose flat!
    // Tested on [h10, h14) -> flat made 0 (0 fills).
    EXPECT_EQ(wf->folds[1].chosen_index, 1u);
    EXPECT_EQ(wf->folds[1].test_run.vs_hold, D("0"));
    EXPECT_EQ(wf->folds[1].test_run.summary.fills, 0u);

    // Aggregate OOS over [h6, h14): -30 + 0 = -30, compounded (1 - 0.03)*1 - 1.
    const auto& oos = wf->out_of_sample;
    EXPECT_EQ(oos.quote_asset, "USD");
    EXPECT_EQ(oos.folds, 2u);
    EXPECT_EQ(oos.positive_vs_hold_folds, 0u);
    EXPECT_EQ(oos.vs_hold, D("-30"));
    EXPECT_EQ(oos.net_pnl, D("-30"));
    EXPECT_EQ(oos.compounded_return_fraction, D("-0.03"));
    EXPECT_EQ(oos.fills, 1u);

    std::ostringstream report;
    FormatWalkForwardReport(report, "toy", *wf);
    const std::string text = report.str();
    EXPECT_NE(text.find("walk-forward toy (2 folds, train 4h, test 4h, "
                        "2 candidates, USD)"),
              std::string::npos);
    EXPECT_NE(text.find("unused tail to"), std::string::npos);
    EXPECT_NE(text.find("out-of-sample (2 folds,"), std::string::npos);
    EXPECT_NE(text.find("-3.00% compounded (-30 net)"), std::string::npos);

    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        ASSERT_FALSE(line.empty());
        EXPECT_NE(line.back(), ' ') << "trailing space on line: " << line;
    }
}

TEST(SweepTest, WalkForwardSkipsAFoldWhoseWindowReplaysNothing) {
    // Hourly bars with none from hour 6 to 8 or after hour 12 (a closed
    // market). With 2h:2h folds from hour 2 to 14: fold 2 tests [h6, h8),
    // fold 3 trains on it and fold 5 tests [h12, h14), so those three are
    // skipped and the others run.
    auto data = std::make_shared<ReplayDataSource>();
    data->SetSymbolInfo(
        {"BTC/USD", D("0.01"), D("0.0001"), D("0.0001"), Decimal()});
    std::vector<types::Bar> bars;
    for (const int h : {0, 1, 2, 3, 4, 5, 8, 9, 10, 11}) {
        types::Bar b;
        b.open_time = Hour(h);
        b.open = b.high = b.low = b.close = D("100");
        bars.push_back(b);
    }
    data->AddBars("BTC/USD", Timeframe::kH1, std::move(bars));
    auto grid = BuildSweepGrid(std::vector<std::string>{"mode=bull,flat"}, {});
    ASSERT_OK(grid);
    auto spec = ParseWalkForwardSpec("2h:2h");
    ASSERT_OK(spec);
    const auto make = [](const config::StrategyParams& params)
        -> types::Result<std::unique_ptr<strategy::Strategy>> {
        return std::make_unique<RegimeToyStrategy>(params.at("mode") ==
                                                   "bull");
    };
    BacktestOptions opts;
    opts.paper.initial_balances = {{"USD", D("1000")}};
    opts.start = Hour(2);
    opts.end = Hour(14);

    auto wf = RunWalkForward(data, *grid, *spec, make, opts);
    ASSERT_OK(wf);
    ASSERT_EQ(wf->folds.size(), 2u);
    EXPECT_EQ(wf->folds[0].number, 1u);
    EXPECT_EQ(wf->folds[1].number, 4u);
    ASSERT_EQ(wf->skipped.size(), 3u);
    EXPECT_EQ(wf->skipped[0].number, 2u);
    EXPECT_FALSE(wf->skipped[0].train_empty);
    EXPECT_EQ(wf->skipped[1].number, 3u);
    EXPECT_TRUE(wf->skipped[1].train_empty);
    EXPECT_EQ(wf->skipped[2].number, 5u);
    EXPECT_FALSE(wf->skipped[2].train_empty);
    EXPECT_EQ(wf->out_of_sample.folds, 2u);

    std::ostringstream report;
    FormatWalkForwardReport(report, "toy", *wf);
    const std::string text = report.str();
    EXPECT_NE(text.find("(2 folds, 3 skipped, train 2h"), std::string::npos)
        << text;
    // The skipped last fold was walked: no unused tail.
    EXPECT_EQ(text.find("unused tail"), std::string::npos) << text;
    EXPECT_NE(text.find("fold 2 skipped: nothing to replay in its test "
                        "window"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("fold 3 skipped: nothing to replay in its train "
                        "window"),
              std::string::npos)
        << text;

    // Every fold empty: nothing to report.
    opts.start = Hour(6);
    opts.end = Hour(8);
    auto none = RunWalkForward(data, *grid, *ParseWalkForwardSpec("1h:1h"),
                               make, opts);
    ASSERT_FALSE(none);
    EXPECT_EQ(none.error().category, ErrorCategory::kNotFound);
    auto sweep = RunSweep(data, *grid, make, opts);
    ASSERT_FALSE(sweep);
    EXPECT_EQ(sweep.error().category, ErrorCategory::kNotFound);
}

TEST(SweepTest,
     AggregateWalkForwardClampsBankruptFoldsAndWeightsMarkoutsByVolume) {
    // Two consecutive bankrupt folds (return_fraction = -2.5 each) clamp each
    // fold's wealth factor at 0 (-100% compounded, never +125%!).
    backtest::WalkForwardFoldResult f1;
    f1.fold = {Day(0), Day(1), Day(1), Day(2)};
    f1.test_run = SyntheticRun(0, "-2500", "1.0", 2, "USD", "1000");
    f1.test_run.summary.return_fraction = D("-2.5");
    f1.test_run.summary.markouts.push_back(
        {std::chrono::seconds(1), 1, D("0.20"), D("1000"), D("2.00")});

    backtest::WalkForwardFoldResult f2;
    f2.fold = {Day(1), Day(2), Day(2), Day(3)};
    f2.test_run = SyntheticRun(0, "-2500", "1.0", 3, "USD", "1000");
    f2.test_run.summary.return_fraction = D("-2.5");
    f2.test_run.summary.markouts.push_back(
        {std::chrono::seconds(1), 2, D("1.80"), D("3000"), D("6.00")});

    const std::vector<backtest::WalkForwardFoldResult> folds = {f1, f2};
    const auto agg = AggregateWalkForward(folds);
    EXPECT_EQ(agg.quote_asset, "USD");
    EXPECT_EQ(agg.compounded_return_fraction, D("-1"));

    // Volume-weighted 1s markout: (0.20 + 1.80) / (1000 + 3000) = +5.00 bps
    // across 3 fills (not the unweighted mean +4.00 bps).
    bool found_1s = false;
    for (const backtest::Markout& m : agg.markouts) {
        if (m.horizon == std::chrono::seconds(1)) {
            found_1s = true;
            EXPECT_EQ(m.fills, 3u);
            EXPECT_EQ(m.pnl, D("2.00"));
            EXPECT_EQ(m.volume, D("4000"));
            EXPECT_EQ(m.bps, D("5.00"));
        }
    }
    EXPECT_TRUE(found_1s);

    // All-empty quote_asset is treated as unshared (consistent with formatter).
    f1.test_run.summary.quote_asset.clear();
    f2.test_run.summary.quote_asset.clear();
    const auto empty_quote_agg = AggregateWalkForward(
        std::vector<backtest::WalkForwardFoldResult>{f1, f2});
    EXPECT_TRUE(empty_quote_agg.quote_asset.empty());
    EXPECT_TRUE(empty_quote_agg.markouts.empty());
}

TEST(SweepTest, FormatsSingularPluralsAndEmptyDurationLabels) {
    auto grid = BuildSweepGrid(std::vector<std::string>{"k=1"}, {});
    ASSERT_OK(grid);

    backtest::SweepResult sr;
    sr.grid = *grid;
    sr.start = Day(0);
    sr.end = Day(1);
    sr.runs.push_back(SyntheticRun(0, "10", "0.01", 1, "USD", "1000"));
    sr.runs[0].summary.return_fraction = D("0.01");
    sr.ranked = {0};
    sr.best_index = 0;

    std::ostringstream sweep_out;
    FormatSweepReport(sweep_out, "toy", sr);
    EXPECT_NE(sweep_out.str().find("sweep toy (1 run, USD)"),
              std::string::npos);

    backtest::WalkForwardResult wf;
    wf.grid = *grid;
    wf.spec = {std::chrono::hours(1), std::chrono::hours(1), "", ""};
    wf.requested_from = Hour(0);
    wf.requested_to = Hour(2);
    backtest::WalkForwardFoldResult fold;
    fold.number = 1;
    fold.fold = {Hour(0), Hour(1), Hour(1), Hour(2)};
    fold.train_runs = sr.runs;
    fold.chosen_index = 0;
    fold.test_run = sr.runs[0];
    wf.folds.push_back(fold);
    wf.out_of_sample = AggregateWalkForward(wf.folds);

    std::ostringstream wf_out;
    FormatWalkForwardReport(wf_out, "toy", wf);
    const std::string wf_text = wf_out.str();
    EXPECT_NE(wf_text.find("walk-forward toy (1 fold, train 3600000ms, "
                           "test 3600000ms, 1 candidate, USD)"),
              std::string::npos);
    EXPECT_NE(wf_text.find("(1 of 1 fold > 0)"), std::string::npos);
}

}  // namespace
