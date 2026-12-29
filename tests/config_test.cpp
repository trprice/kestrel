#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
#include <tuple>

#include "binanceus_trading_test_support.hpp"
#include "kestrel/backtest/replay_data_source.hpp"
#include "kestrel/config/configuration.hpp"
#include "kestrel/config/schwab_token_store.hpp"
#include "kestrel/db/database.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/trading/binanceus_trading_venue.hpp"
#include "kestrel/trading/client_order_id.hpp"
#include "kestrel/trading/kraken_trading_venue.hpp"
#include "kestrel/trading/paper_trading_venue.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;

config::LoadOptions NoEnv(std::map<std::string, std::string> env = {}) {
    config::LoadOptions o;
    o.getenv = [env](const std::string& k) -> std::optional<std::string> {
        if (auto it = env.find(k); it != env.end()) {
            return it->second;
        }
        return std::nullopt;
    };
    o.base_dir = std::filesystem::temp_directory_path() / "kestrel-no-such-dir";
    return o;
}

constexpr const char* kKrakenToml = R"(
[general]
provider = "kraken"
mode = "paper"
symbols = ["btc/usd", "ETH-USD"]

[paper]
initial_balances = { USD = "25000.50", BTC = 2 }
maker_fee_bps = 10
taker_fee_bps = 12.5
slippage_bps = "3"
)";

TEST(Config, LimitFillModelDefaultsToCrossAndAcceptsConservative) {
    auto def = config::KrakenConfiguration::Parse(kKrakenToml, NoEnv());
    ASSERT_OK(def);
    EXPECT_EQ(def->GetPaperOptions().limit_fill_model,
              trading::LimitFillModel::kCross);

    const std::string base = kKrakenToml;
    auto conservative = config::KrakenConfiguration::Parse(
        base + "limit_fill_model = \"conservative\"\n", NoEnv());
    ASSERT_OK(conservative);
    EXPECT_EQ(conservative->GetPaperOptions().limit_fill_model,
              trading::LimitFillModel::kConservative);

    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "limit_fill_model = \"nope\"\n", NoEnv())
                     .has_value());
}

TEST(Config, PaperKeysOfTheWrongTypeAreRefused) {
    const std::string base = kKrakenToml;
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "default_quote_asset = 100\n", NoEnv())
                     .has_value());
    EXPECT_FALSE(
        config::KrakenConfiguration::Parse(
            base + "cap_limit_fills_at_quote_size = \"yes\"\n", NoEnv())
            .has_value());
    auto ok = config::KrakenConfiguration::Parse(
        base + "cap_limit_fills_at_quote_size = true\n", NoEnv());
    ASSERT_OK(ok);
    EXPECT_TRUE(ok->GetPaperOptions().cap_limit_fills_at_quote_size);
}

TEST(Config, PaperFeeChangesAreReadAndChecked) {
    const std::string base = kKrakenToml;
    const std::string all =
        "\n[[paper.fee_changes]]\nfrom = \"2027-01-15T07:00:00-05:00\"\n"
        "maker_fee_bps = 50\ntaker_fee_bps = 90\n";
    const std::string btc = all + "symbols = [\"btc/usd\"]\n";
    auto set = config::KrakenConfiguration::Parse(base + all + btc, NoEnv());
    ASSERT_OK(set);
    const auto& changes = set->GetPaperOptions().fee_changes;
    ASSERT_EQ(changes.size(), 2u);
    EXPECT_EQ(changes[0].from,
              types::ParseTimestamp("2027-01-15T12:00:00Z").value());
    EXPECT_EQ(changes[0].maker_fee_rate, D("0.005"));
    EXPECT_EQ(changes[0].taker_fee_rate, D("0.009"));
    EXPECT_TRUE(changes[0].symbols.empty());
    EXPECT_EQ(changes[1].symbols, std::vector<types::Symbol>{"BTC/USD"});

    const std::string head = "\n[[paper.fee_changes]]\n";
    const std::string fees = "maker_fee_bps = 1\ntaker_fee_bps = 2\n";
    const std::string dated = head + "from = \"2027-01-15\"\n";
    for (const std::string& bad :
         {head + fees,                           // no time
          head + fees + "from = \"January\"\n",  // not a time
          dated + "maker_fee_bps = 1\n",         // no taker
          dated + "maker_fee_bps = -1\ntaker_fee_bps = 2\n",
          dated + fees + "symbols = [\"ZZZ/USD\"]\n",  // not traded
          dated + fees + "symbols = []\n",
          dated + fees + "symbol = \"BTC/USD\"\n",  // unknown key
          all + all, btc + btc,                     // set twice
          std::string("fee_changes = 5\n")}) {
        EXPECT_FALSE(
            config::KrakenConfiguration::Parse(base + bad, NoEnv()).has_value())
            << bad;
    }
}

TEST(Config, PaperShortingIsOffByDefaultAndTakesAMargin) {
    auto def = config::KrakenConfiguration::Parse(kKrakenToml, NoEnv());
    ASSERT_OK(def);
    EXPECT_FALSE(def->GetPaperOptions().allow_short);
    EXPECT_EQ(def->GetPaperOptions().short_margin, D("1.5"));
    EXPECT_EQ(def->GetPaperOptions().short_maintenance_margin, D("1"));
    EXPECT_EQ(def->GetPaperOptions().short_borrow_rate, D("0"));

    const std::string base = kKrakenToml;
    auto set = config::KrakenConfiguration::Parse(
        base +
            "allow_short = true\n"
            "short_margin = 2\n"
            "short_maintenance_margin = 1.25\n"
            "short_borrow_bps = 300\n",
        NoEnv());
    ASSERT_OK(set);
    EXPECT_TRUE(set->GetPaperOptions().allow_short);
    EXPECT_EQ(set->GetPaperOptions().short_margin, D("2"));
    EXPECT_EQ(set->GetPaperOptions().short_maintenance_margin, D("1.25"));
    EXPECT_EQ(set->GetPaperOptions().short_borrow_rate, D("0.03"));

    // Tight short_margin >= 1 still works with the default maintenance (1).
    auto tight = config::KrakenConfiguration::Parse(
        base + "allow_short = true\nshort_margin = 1.1\n", NoEnv());
    ASSERT_OK(tight);
    EXPECT_EQ(tight->GetPaperOptions().short_margin, D("1.1"));
    EXPECT_EQ(tight->GetPaperOptions().short_maintenance_margin, D("1"));

    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "short_margin = 0.9\n", NoEnv())
                     .has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "short_maintenance_margin = 0.9\n", NoEnv())
                     .has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "short_maintenance_margin = 0\n", NoEnv())
                     .has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "short_maintenance_margin = 1.6\n", NoEnv())
                     .has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "short_margin = 1.2\n"
                            "short_maintenance_margin = 1.25\n",
                     NoEnv())
                     .has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "short_borrow_bps = -1\n", NoEnv())
                     .has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "short_borrow_bps = \"nope\"\n", NoEnv())
                     .has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "short_maintenance_margin = true\n", NoEnv())
                     .has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "allow_short = \"yes\"\n", NoEnv())
                     .has_value());
}

TEST(Config, PaperLatencyDefaultsToNone) {
    auto def = config::KrakenConfiguration::Parse(kKrakenToml, NoEnv());
    ASSERT_OK(def);
    EXPECT_EQ(def->GetPaperOptions().order_latency.count(), 0);
    EXPECT_EQ(def->GetPaperOptions().report_latency.count(), 0);

    const std::string base = kKrakenToml;
    auto set = config::KrakenConfiguration::Parse(
        base + "order_latency_ms = 130\nreport_latency_ms = 600\n", NoEnv());
    ASSERT_OK(set);
    EXPECT_EQ(set->GetPaperOptions().order_latency.count(), 130);
    EXPECT_EQ(set->GetPaperOptions().report_latency.count(), 600);
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "order_latency_ms = -1\n", NoEnv())
                     .has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     base + "report_latency_ms = 0.5\n", NoEnv())
                     .has_value());
}

TEST(Config, DatabaseSectionIsOptionalAndTakesPasswordFromEnv) {
    auto none = config::KrakenConfiguration::Parse(kKrakenToml, NoEnv());
    ASSERT_OK(none);
    EXPECT_FALSE(none->GetDatabase().has_value());

    const std::string toml = std::string(kKrakenToml) +
                             "\n[database]\nhost = \"db.local\"\nport = 5433\n"
                             "dbname = \"bars\"\nuser = \"kes\"\n";
    auto cfg = config::KrakenConfiguration::Parse(
        toml, NoEnv({{"KESTREL_DATABASE_PASSWORD", "hunter2"}}));
    ASSERT_OK(cfg);
    ASSERT_TRUE(cfg->GetDatabase().has_value());
    EXPECT_EQ(cfg->GetDatabase()->host, "db.local");
    EXPECT_EQ(cfg->GetDatabase()->port, 5433);
    EXPECT_EQ(cfg->GetDatabase()->dbname, "bars");
    EXPECT_EQ(cfg->GetDatabase()->user, "kes");
    EXPECT_EQ(cfg->GetDatabase()->password, "hunter2");
    EXPECT_EQ(cfg->GetDatabase()->statement_timeout, std::chrono::minutes(5));
}

// The shipped examples must load: every key in them is one Kestrel knows.
TEST(Config, TheExampleConfigsLoad) {
    const auto dir =
        std::filesystem::path(KESTREL_TEST_DATA_DIR) / ".." / ".." / "config";
    int loaded = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        const auto name = entry.path().filename().string();
        if (!name.ends_with(".example.toml") || name.starts_with("secrets")) {
            continue;
        }
        auto cfg = config::LoadConfiguration(entry.path());
        EXPECT_TRUE(cfg.has_value())
            << name << ": " << (cfg ? "" : cfg.error().ToString());
        ++loaded;
    }
    EXPECT_GE(loaded, 3);
}

// The NQ paper run's config builds its strategy at the tested settings.
TEST(Config, TheNqNoiseBreakoutExampleBuildsItsStrategy) {
    const auto path = std::filesystem::path(KESTREL_TEST_DATA_DIR) / ".." /
                      ".." / "config" / "ibkr-nq-noise-breakout.example.toml";
    auto cfg = config::LoadConfiguration(path);
    ASSERT_TRUE(cfg.has_value()) << cfg.error().ToString();
    EXPECT_EQ((*cfg)->GetProvider(), config::Provider::kIbkr);
    auto strategy = CreateStrategy("noise_breakout", **cfg);
    ASSERT_TRUE(strategy.has_value()) << strategy.error().ToString();
    const auto needs = (*strategy)->Needs();
    EXPECT_EQ(needs.symbols, std::vector<types::Symbol>{"NQ"});
    EXPECT_EQ(needs.warmup_bars, 1248u);
    const auto paper = (*cfg)->GetPaperOptions();
    EXPECT_TRUE(paper.allow_short);
    EXPECT_EQ(paper.taker_fee_rate, D("0.0000045"));
    // Fills at IBKR's own touch: the run measures the real cost.
    EXPECT_TRUE(paper.slippage.IsZero());
}

TEST(Config, UnknownKeysAndTablesAreErrors) {
    const std::string base = kKrakenToml;
    for (const char* extra :
         {"\n[recordng]\nenabled = true\n", "\n[database]\nprot = 5433\n",
          "\n[kraken]\nrest_ulr = \"https://example.test\"\n"}) {
        auto cfg = config::KrakenConfiguration::Parse(base + extra, NoEnv());
        ASSERT_FALSE(cfg.has_value()) << extra;
        EXPECT_NE(cfg.error().message.find("unknown"), std::string::npos)
            << cfg.error().message;
    }
    // Each provider checks its own section.
    const auto as = [&base](const char* provider) {
        std::string text = base;
        text.replace(text.find("\"kraken\""), 8,
                     "\"" + std::string(provider) + "\"");
        return text;
    };
    auto binance = config::BinanceUSConfiguration::Parse(
        as("binanceus") + "\n[binanceus]\nws = \"wss://example.test\"\n",
        NoEnv());
    ASSERT_FALSE(binance.has_value());
    EXPECT_NE(binance.error().message.find("unknown key 'ws'"),
              std::string::npos)
        << binance.error().message;
    auto schwab = config::SchwabConfiguration::Parse(
        as("schwab") + "\n[schwab]\ntoken_fiile = \"t.json\"\n", NoEnv());
    ASSERT_FALSE(schwab.has_value());
    EXPECT_NE(schwab.error().message.find("unknown key 'token_fiile'"),
              std::string::npos)
        << schwab.error().message;
    // [general] and [paper] are checked too.
    std::string general = base;
    general.insert(general.find("[general]") + 10, "simbols = [\"X\"]\n");
    EXPECT_FALSE(config::KrakenConfiguration::Parse(general, NoEnv()));
    std::string paper = base;
    paper.insert(paper.find("[paper]") + 8, "slipage_bps = 5\n");
    EXPECT_FALSE(config::KrakenConfiguration::Parse(paper, NoEnv()));
    // Another provider's section is allowed, and not read.
    EXPECT_TRUE(config::KrakenConfiguration::Parse(
        base + "\n[schwab]\nextended_hours = true\n", NoEnv()));
    // A credential in the main file still says so, not "unknown key".
    auto secret = config::KrakenConfiguration::Parse(
        base + "\n[database]\npassword = \"x\"\n", NoEnv());
    ASSERT_FALSE(secret.has_value());
    EXPECT_NE(secret.error().message.find("credentials"), std::string::npos);
}

// The database's disk is checked at / when it runs here, at disk_path if
// set (empty: not at all), and not otherwise.
TEST(Config, DatabaseDiskPath) {
    const auto disk = [](const std::string& section) {
        auto cfg = config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) + "\n[database]\n" + section, NoEnv());
        EXPECT_TRUE(cfg.has_value());
        return cfg ? cfg->GetDatabase()->disk_path : "?";
    };
    EXPECT_EQ(disk(""), "/");
    EXPECT_EQ(disk("host = \"localhost\"\n"), "/");
    EXPECT_EQ(disk("host = \"/var/run/postgresql\"\n"), "/");
    EXPECT_EQ(disk("host = \"db.local\"\n"), "");
    EXPECT_EQ(disk("host = \"db.local\"\ndisk_path = \"/srv\"\n"), "/srv");
    EXPECT_EQ(disk("disk_path = \"\"\n"), "");
    EXPECT_FALSE(
        config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) + "\n[database]\ndisk_path = 1\n", NoEnv())
            .has_value());
}

TEST(Config, LowDiskMessage) {
    constexpr std::uintmax_t kGb = 1'000'000'000;
    EXPECT_FALSE(db::LowDiskMessage("/", 58 * kGb, 111 * kGb));
    EXPECT_FALSE(db::LowDiskMessage("/", 0, 0));  // nothing read
    // Under 10% free, or under 5 GB.
    EXPECT_EQ(db::LowDiskMessage("/", 9 * kGb, 100 * kGb),
              "database disk nearly full: 9.0 GB free of 100.0 GB (9%) at /");
    EXPECT_EQ(db::LowDiskMessage("/data", 4'500'000'000, 20 * kGb),
              "database disk nearly full: 4.5 GB free of 20.0 GB (22%) at "
              "/data");
}

TEST(Config, DatabaseStatementTimeout) {
    const auto parse = [](const std::string& value) {
        return config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) +
                "\n[database]\nstatement_timeout_ms = " + value + "\n",
            NoEnv());
    };
    auto set = parse("60000");
    ASSERT_OK(set);
    EXPECT_EQ(set->GetDatabase()->statement_timeout, std::chrono::minutes(1));
    auto none = parse("0");
    ASSERT_OK(none);
    EXPECT_EQ(none->GetDatabase()->statement_timeout.count(), 0);
    for (const char* bad : {"-1", "1.5", "\"30s\""}) {
        EXPECT_FALSE(parse(bad).has_value()) << bad;
    }
}

TEST(Config, DatabasePasswordInMainConfigIsRejected) {
    const std::string toml =
        std::string(kKrakenToml) + "\n[database]\npassword = \"x\"\n";
    EXPECT_FALSE(config::KrakenConfiguration::Parse(toml, NoEnv()).has_value());
}

TEST(Config, KrakenPaperDefaultsAndOverrides) {
    auto cfg = config::KrakenConfiguration::Parse(kKrakenToml, NoEnv());
    ASSERT_OK(cfg);
    EXPECT_EQ(cfg->GetMode(), config::Mode::kPaper);
    EXPECT_EQ(cfg->GetProvider(), config::Provider::kKraken);
    EXPECT_EQ(cfg->GetSymbols(),
              (std::vector<std::string>{"BTC/USD", "ETH/USD"}));
    const auto& paper = cfg->GetPaperOptions();
    EXPECT_EQ(paper.initial_balances.at("USD"), D("25000.50"));
    EXPECT_EQ(paper.initial_balances.at("BTC"), D("2"));
    EXPECT_EQ(paper.maker_fee_rate, D("0.0010"));
    EXPECT_EQ(paper.taker_fee_rate, D("0.00125"));
    EXPECT_EQ(paper.slippage, D("0.0003"));
    EXPECT_EQ(cfg->RestUrl(), "https://api.kraken.com");
    EXPECT_EQ(cfg->WsUrl(), "wss://ws.kraken.com/v2");
    EXPECT_EQ(cfg->WsAuthUrl(), "wss://ws-auth.kraken.com/v2");
    EXPECT_FALSE(cfg->Credentials().has_value());

    auto custom = config::KrakenConfiguration::Parse(
        std::string(kKrakenToml) +
            "\n[kraken]\nrest_url = \"https://api.kraken.test\"\n"
            "ws_url = \"wss://ws.kraken.test/v2\"\n"
            "ws_auth_url = \"wss://ws-auth.kraken.test/v2\"\n",
        NoEnv());
    ASSERT_OK(custom);
    EXPECT_EQ(custom->RestUrl(), "https://api.kraken.test");
    EXPECT_EQ(custom->WsUrl(), "wss://ws.kraken.test/v2");
    EXPECT_EQ(custom->WsAuthUrl(), "wss://ws-auth.kraken.test/v2");

    EXPECT_FALSE(
        config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) + "\n[kraken]\nws_auth_url = 123\n",
            NoEnv())
            .has_value());
}

TEST(Config, LiveModeAndSymbolsValidation) {
    auto live = config::KrakenConfiguration::Parse(
        "[general]\nmode='live'\nsymbols=['BTC/USD']", NoEnv());
    ASSERT_OK(live);
    EXPECT_EQ(live->GetMode(), config::Mode::kLive);

    EXPECT_FALSE(
        config::KrakenConfiguration::Parse("[general]\nsymbols=[]", NoEnv())
            .has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     "[general]\nmode='yolo'\nsymbols=['A']", NoEnv())
                     .has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     "[general]\nsymbols=['not valid!']", NoEnv())
                     .has_value());
    EXPECT_FALSE(
        config::KrakenConfiguration::Parse("symbols = [", NoEnv()).has_value());
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     "[general]\nprovider='schwab'\nsymbols=['A']", NoEnv())
                     .has_value());
}

TEST(Config, CredentialsFromEnvironment) {
    auto cfg = config::KrakenConfiguration::Parse(
        kKrakenToml, NoEnv({{"KESTREL_KRAKEN_API_KEY", "key"},
                            {"KESTREL_KRAKEN_API_SECRET", "c2VjcmV0"}}));
    ASSERT_OK(cfg);
    ASSERT_TRUE(cfg->Credentials().has_value());
    EXPECT_EQ(cfg->Credentials()->api_key, "key");
    EXPECT_EQ(cfg->Credentials()->api_secret, "c2VjcmV0");

    auto half = config::KrakenConfiguration::Parse(
        kKrakenToml, NoEnv({{"KESTREL_KRAKEN_API_KEY", "key"}}));
    EXPECT_FALSE(half.has_value());
}

TEST(Config, CredentialsFromSecretsFile) {
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-config-test";
    std::filesystem::create_directories(dir);
    {
        std::ofstream(dir / "secrets.toml")
            << "[binanceus]\napi_key='k'\napi_secret='s'\n";
    }
    auto o = NoEnv();
    o.base_dir = dir;
    auto cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nsymbols=['BTC/USD']", o);
    ASSERT_OK(cfg);
    ASSERT_TRUE(cfg->Credentials().has_value());
    EXPECT_EQ(cfg->Credentials()->api_secret, "s");

    // An explicitly named secrets file that is missing is an error, not a
    // silent skip.
    auto missing = config::BinanceUSConfiguration::Parse(
        "[general]\nsymbols=['BTC/USD']\nsecrets_file='nope.toml'", o);
    EXPECT_FALSE(missing.has_value());
    std::filesystem::remove_all(dir);
}

TEST(Config, SecretsFileIsReadAndPermissionCheckedOncePerLoad) {
    struct ScopedUnsetEnv {
        std::vector<std::pair<std::string, std::optional<std::string>>> saved;
        ScopedUnsetEnv(std::initializer_list<const char*> names) {
            for (const char* name : names) {
                const char* cur = std::getenv(name);
                saved.emplace_back(
                    name, cur ? std::optional<std::string>(cur) : std::nullopt);
                unsetenv(name);
            }
        }
        ~ScopedUnsetEnv() {
            for (const auto& [name, val] : saved) {
                if (val) {
                    setenv(name.c_str(), val->c_str(), 1);
                } else {
                    unsetenv(name.c_str());
                }
            }
        }
    } clean_env{"KESTREL_SECRETS_FILE",
                "KESTREL_DATABASE_PASSWORD",
                "KESTREL_ALERTS_DISCORD_WEBHOOK_URL",
                "KESTREL_ALERTS_HEARTBEAT_PING_KEY",
                "KESTREL_KRAKEN_API_KEY",
                "KESTREL_KRAKEN_API_SECRET"};

    struct TempDir {
        std::filesystem::path path =
            std::filesystem::temp_directory_path() / "kestrel-secrets-once";
        TempDir() {
            std::filesystem::remove_all(path);
            std::filesystem::create_directories(path);
        }
        ~TempDir() { std::filesystem::remove_all(path); }
    } dir;

    struct ScopedSink {
        std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> sink =
            std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(16);
        ScopedSink() {
            sink->set_level(spdlog::level::warn);
            spdlog::default_logger()->sinks().push_back(sink);
        }
        ~ScopedSink() { std::erase(spdlog::default_logger()->sinks(), sink); }
        std::size_t Count(std::string_view needle) const {
            std::size_t hits = 0;
            for (const auto& line : sink->last_formatted()) {
                if (line.find(needle) != std::string::npos) {
                    ++hits;
                }
            }
            return hits;
        }
    };

    const std::string webhook = "https://discord.com/api/webhooks/123/tok-en_1";
    const auto secrets_path = dir.path / "secrets.toml";
    {
        std::ofstream(secrets_path)
            << "[database]\npassword = 'db-pw'\n"
            << "[alerts]\ndiscord_webhook_url = '" << webhook << "'\n"
            << "heartbeat_ping_key = 'hb-key_1'\n"
            << "[kraken]\napi_key = 'kr-k'\napi_secret = 'c2VjcmV0'\n"
            << "[databento]\napi_key = 'db-api'\n";
    }
    std::filesystem::permissions(secrets_path,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write |
                                     std::filesystem::perms::others_read);
    const auto cfg_path = dir.path / "kraken.toml";
    const std::string kraken_toml =
        "[general]\nprovider = 'kraken'\nsymbols = ['BTC/USD']\n"
        "[database]\ndbname = 'kestrel_test'\n"
        "[alerts]\nheartbeat_slug = 'btc'\n";
    {
        std::ofstream(cfg_path) << kraken_toml;
    }

    {
        ScopedSink warnings;
        auto loaded = config::LoadConfiguration(cfg_path);
        ASSERT_OK(loaded);
        const auto* kraken =
            dynamic_cast<const config::KrakenConfiguration*>(loaded->get());
        ASSERT_NE(kraken, nullptr);
        ASSERT_TRUE(kraken->GetDatabase().has_value());
        EXPECT_EQ(kraken->GetDatabase()->password, "db-pw");
        ASSERT_TRUE(kraken->GetAlerts().credentials.has_value());
        EXPECT_EQ(kraken->GetAlerts().credentials->discord_webhook_url,
                  webhook);
        EXPECT_EQ(kraken->GetAlerts().credentials->heartbeat_ping_key,
                  "hb-key_1");
        ASSERT_TRUE(kraken->Credentials().has_value());
        EXPECT_EQ(kraken->Credentials()->api_key, "kr-k");
        EXPECT_EQ(warnings.Count("accessible to other users"), 1u);
    }

    {
        ScopedSink warnings;
        auto o = NoEnv();
        o.base_dir = dir.path;
        auto db_cfg = config::DatabentoConfiguration::Parse(
            "[general]\nprovider = 'databento'\nsymbols = ['SPY']\n"
            "[database]\ndbname = 'kestrel_test'\n"
            "[alerts]\nheartbeat_slug = 'spy'\n",
            o);
        ASSERT_OK(db_cfg);
        EXPECT_EQ(db_cfg->GetDatabase()->password, "db-pw");
        ASSERT_TRUE(db_cfg->Credentials().has_value());
        EXPECT_EQ(db_cfg->Credentials()->api_key, "db-api");
        EXPECT_EQ(warnings.Count("accessible to other users"), 1u);
    }

    std::filesystem::permissions(secrets_path,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write);
    {
        ScopedSink warnings;
        ASSERT_OK(config::LoadConfiguration(cfg_path));
        EXPECT_EQ(warnings.Count("accessible to other users"), 0u);
    }
}

TEST(Config, RefusesCredentialsInTheMainFile) {
    auto cfg = config::KrakenConfiguration::Parse(
        "[general]\nsymbols=['BTC/USD']\n[kraken]\napi_secret='oops'", NoEnv());
    ASSERT_FALSE(cfg.has_value());
    EXPECT_NE(cfg.error().message.find("secrets"), std::string::npos);
    EXPECT_FALSE(
        config::SchwabConfiguration::Parse(
            "[general]\nsymbols=['AAPL']\n[schwab]\napp_secret='x'", NoEnv())
            .has_value());
}

TEST(Config, AlertsAreOffWithoutAWebhook) {
    auto cfg = config::KrakenConfiguration::Parse(kKrakenToml, NoEnv());
    ASSERT_OK(cfg);
    EXPECT_FALSE(cfg->GetAlerts().credentials.has_value());
    EXPECT_TRUE(cfg->GetAlerts().enabled);
    EXPECT_TRUE(cfg->GetAlerts().lifecycle);
}

TEST(Config, AlertsTakeTheWebhookFromTheSecrets) {
    const std::string url = "https://discord.com/api/webhooks/123/tok-en_1";
    const std::string toml = std::string(kKrakenToml) +
                             "\n[alerts]\nenabled = false\nlifecycle = false\n"
                             "name = \"btc-paper\"\n";
    auto cfg = config::KrakenConfiguration::Parse(
        toml, NoEnv({{"KESTREL_ALERTS_DISCORD_WEBHOOK_URL", url}}));
    ASSERT_OK(cfg);
    ASSERT_TRUE(cfg->GetAlerts().credentials.has_value());
    EXPECT_EQ(cfg->GetAlerts().credentials->discord_webhook_url, url);
    EXPECT_FALSE(cfg->GetAlerts().enabled);
    EXPECT_FALSE(cfg->GetAlerts().lifecycle);
    EXPECT_EQ(cfg->GetAlerts().name, "btc-paper");

    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-alerts-config-test";
    std::filesystem::create_directories(dir);
    {
        std::ofstream(dir / "secrets.toml")
            << "[alerts]\ndiscord_webhook_url = '" << url << "'\n";
    }
    auto o = NoEnv();
    o.base_dir = dir;
    auto from_file = config::KrakenConfiguration::Parse(kKrakenToml, o);
    std::filesystem::remove_all(dir);
    ASSERT_OK(from_file);
    ASSERT_TRUE(from_file->GetAlerts().credentials.has_value());
    EXPECT_EQ(from_file->GetAlerts().credentials->discord_webhook_url, url);
}

TEST(Config, AlertsTakeTheEnvironmentOverTheSecretsFile) {
    const std::string file_url = "https://discord.com/api/webhooks/1/from-file";
    const std::string env_url = "https://discord.com/api/webhooks/2/from-env";
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-alerts-env-test";
    std::filesystem::create_directories(dir);
    {
        std::ofstream(dir / "secrets.toml")
            << "[alerts]\ndiscord_webhook_url = '" << file_url << "'\n";
    }
    std::filesystem::permissions(dir / "secrets.toml",
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write);
    auto o = NoEnv({{"KESTREL_ALERTS_DISCORD_WEBHOOK_URL", env_url}});
    o.base_dir = dir;
    auto cfg = config::KrakenConfiguration::Parse(kKrakenToml, o);
    std::filesystem::remove_all(dir);
    ASSERT_OK(cfg);
    ASSERT_TRUE(cfg->GetAlerts().credentials.has_value());
    EXPECT_EQ(cfg->GetAlerts().credentials->discord_webhook_url, env_url);
}

TEST(Config, AlertsTakeTheReportWebhookOnItsOwn) {
    const std::string url = "https://discord.com/api/webhooks/9/report-tok";
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-alerts-report-test";
    std::filesystem::create_directories(dir);
    {
        std::ofstream(dir / "secrets.toml")
            << "[alerts]\nreport_webhook_url = '" << url << "'\n";
    }
    std::filesystem::permissions(dir / "secrets.toml",
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write);
    auto o = NoEnv();
    o.base_dir = dir;
    auto cfg = config::KrakenConfiguration::Parse(kKrakenToml, o);
    std::filesystem::remove_all(dir);
    ASSERT_OK(cfg);
    ASSERT_TRUE(cfg->GetAlerts().credentials.has_value());
    EXPECT_EQ(cfg->GetAlerts().credentials->report_webhook_url, url);
    EXPECT_TRUE(cfg->GetAlerts().credentials->discord_webhook_url.empty());

    const std::string env_url = "https://discord.com/api/webhooks/8/env-tok";
    auto from_env = config::KrakenConfiguration::Parse(
        kKrakenToml, NoEnv({{"KESTREL_ALERTS_REPORT_WEBHOOK_URL", env_url}}));
    ASSERT_OK(from_env);
    EXPECT_EQ(from_env->GetAlerts().credentials->report_webhook_url, env_url);

    auto bad = config::KrakenConfiguration::Parse(
        kKrakenToml, NoEnv({{"KESTREL_ALERTS_REPORT_WEBHOOK_URL",
                             "https://example.com/hooks/secret-token"}}));
    ASSERT_FALSE(bad.has_value());
    EXPECT_NE(bad.error().message.find("report_webhook_url is not a Discord"),
              std::string::npos);
    EXPECT_EQ(bad.error().message.find("secret-token"), std::string::npos);
}

TEST(Config, AlertsRefuseAMisspeltKeyInTheSecretsFile) {
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-alerts-typo-test";
    std::filesystem::create_directories(dir);
    {
        std::ofstream(dir / "secrets.toml")
            << "[alerts]\nwebhook_url = "
               "'https://discord.com/api/webhooks/1/tok'\n";
    }
    std::filesystem::permissions(dir / "secrets.toml",
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write);
    auto o = NoEnv();
    o.base_dir = dir;
    auto cfg = config::KrakenConfiguration::Parse(kKrakenToml, o);
    std::filesystem::remove_all(dir);
    ASSERT_FALSE(cfg.has_value());
    EXPECT_NE(cfg.error().message.find("unknown key 'webhook_url'"),
              std::string::npos);
    EXPECT_EQ(cfg.error().message.find("tok"), std::string::npos);
}

TEST(Config, AlertsRefuseTheWrongTypes) {
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     std::string(kKrakenToml) + "\nalerts = 5\n", NoEnv())
                     .has_value());
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-alerts-type-test";
    for (const char* secrets :
         {"alerts = 'x'\n", "[alerts]\ndiscord_webhook_url = 5\n"}) {
        std::filesystem::create_directories(dir);
        {
            std::ofstream(dir / "secrets.toml") << secrets;
        }
        std::filesystem::permissions(dir / "secrets.toml",
                                     std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write);
        auto o = NoEnv();
        o.base_dir = dir;
        auto cfg = config::KrakenConfiguration::Parse(kKrakenToml, o);
        std::filesystem::remove_all(dir);
        EXPECT_FALSE(cfg.has_value()) << secrets;
    }
}

TEST(Config, AlertsNameIsOneShortLine) {
    for (const std::string& name :
         {std::string("a\\nb"), std::string(101, 'x')}) {
        auto cfg = config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) + "\n[alerts]\nname = \"" + name + "\"\n",
            NoEnv());
        EXPECT_FALSE(cfg.has_value()) << name;
    }
    auto ok = config::KrakenConfiguration::Parse(
        std::string(kKrakenToml) + "\n[alerts]\nname = \"" +
            std::string(100, 'x') + "\"\n",
        NoEnv());
    ASSERT_OK(ok);
}

TEST(Config, AlertsRefuseABadWebhookWithoutEchoingIt) {
    auto cfg = config::KrakenConfiguration::Parse(
        kKrakenToml, NoEnv({{"KESTREL_ALERTS_DISCORD_WEBHOOK_URL",
                             "https://example.com/hooks/secret-token"}}));
    ASSERT_FALSE(cfg.has_value());
    EXPECT_NE(cfg.error().message.find("not a Discord webhook"),
              std::string::npos);
    EXPECT_EQ(cfg.error().message.find("secret-token"), std::string::npos);
}

TEST(Config, AlertsRefuseAWebhookInTheMainFile) {
    for (const char* key :
         {"discord_webhook_url", "webhook_url", "heartbeat_url",
          "heartbeat_ping_key", "ping_key", "report_webhook_url", "token"}) {
        auto cfg = config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) + "\n[alerts]\n" + key + " = 'x'\n",
            NoEnv());
        ASSERT_FALSE(cfg.has_value()) << key;
        EXPECT_NE(cfg.error().message.find("never the main config"),
                  std::string::npos)
            << key;
    }
}

// Only one trailing '/' is stripped; "//" anywhere is refused (above).
TEST(Config, AlertsHeartbeatBaseUrlLosesItsTrailingSlash) {
    auto parsed = config::KrakenConfiguration::Parse(
        std::string(kKrakenToml) +
            "\n[alerts]\nheartbeat_base_url = 'https://hc-ping.com/'\n",
        NoEnv());
    ASSERT_OK(parsed);
    EXPECT_EQ(parsed->GetAlerts().heartbeat_base_url, "https://hc-ping.com");
}

TEST(Config, AlertsTakeHeartbeatSettingsAndPingKeyFromSecretsAndEnv) {
    const std::string toml =
        std::string(kKrakenToml) +
        "\n[alerts]\nheartbeat_slug = 'zec_mm-live1'\n"
        "heartbeat_interval_ms = 60000\n"
        "heartbeat_base_url = 'https://hc.example.com:8443/ping/'\n";
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-alerts-hb-test";
    std::filesystem::create_directories(dir);
    {
        std::ofstream(dir / "secrets.toml")
            << "[alerts]\nheartbeat_ping_key = 'file-key_123'\n";
    }
    std::filesystem::permissions(dir / "secrets.toml",
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write);
    auto o = NoEnv();
    o.base_dir = dir;
    auto from_file = config::KrakenConfiguration::Parse(toml, o);
    ASSERT_OK(from_file);
    const auto& alerts = from_file->GetAlerts();
    EXPECT_EQ(alerts.heartbeat_slug, "zec_mm-live1");
    EXPECT_EQ(alerts.heartbeat_interval, std::chrono::milliseconds(60'000));
    EXPECT_EQ(alerts.heartbeat_base_url, "https://hc.example.com:8443/ping");
    ASSERT_TRUE(alerts.credentials.has_value());
    EXPECT_TRUE(alerts.credentials->discord_webhook_url.empty());
    EXPECT_EQ(alerts.credentials->heartbeat_ping_key, "file-key_123");
    EXPECT_EQ(alerts.HeartbeatUrl(),
              "https://hc.example.com:8443/ping/file-key_123/zec_mm-live1");
    EXPECT_EQ(alerts.RedactedHeartbeatUrl(),
              "https://hc.example.com:8443/ping/<secret>/zec_mm-live1");

    auto from_env = config::KrakenConfiguration::Parse(toml, [&] {
        auto env =
            NoEnv({{"KESTREL_ALERTS_HEARTBEAT_PING_KEY", "env-key_999"}});
        env.base_dir = dir;
        return env;
    }());
    std::filesystem::remove_all(dir);
    ASSERT_OK(from_env);
    EXPECT_EQ(from_env->GetAlerts().HeartbeatUrl(),
              "https://hc.example.com:8443/ping/env-key_999/zec_mm-live1");
}

TEST(Config, AlertsDecoupleDiscordAndHeartbeatWarnings) {
    const auto capture = [](auto fn) {
        auto sink = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(16);
        sink->set_level(spdlog::level::warn);
        auto& sinks = spdlog::default_logger()->sinks();
        sinks.push_back(sink);
        fn();
        std::erase(sinks, sink);
        std::string joined;
        for (const auto& line : sink->last_formatted()) {
            joined += line;
        }
        return joined;
    };

    // Heartbeat-only config with ping key: no missing-Discord warning.
    const std::string hb_only = capture([] {
        auto cfg = config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) + "\n[alerts]\nheartbeat_slug = 'btc'\n",
            NoEnv({{"KESTREL_ALERTS_HEARTBEAT_PING_KEY", "ping-key-22"}}));
        ASSERT_OK(cfg);
    });
    EXPECT_EQ(hb_only, "");

    // Heartbeat slug without ping key: warns about ping key, not Discord.
    const std::string missing_key = capture([] {
        auto cfg = config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) + "\n[alerts]\nheartbeat_slug = 'btc'\n",
            NoEnv());
        ASSERT_OK(cfg);
        EXPECT_FALSE(cfg->GetAlerts().HeartbeatUrl().has_value());
    });
    EXPECT_NE(missing_key.find("no heartbeat_ping_key"), std::string::npos)
        << missing_key;
    EXPECT_EQ(missing_key.find("discord_webhook_url"), std::string::npos)
        << missing_key;

    // Heartbeat + Discord-only key (`name`) without Discord webhook: warns on
    // missing Discord webhook.
    const std::string missing_discord = capture([] {
        auto cfg = config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) +
                "\n[alerts]\nname = 'desk'\nheartbeat_slug = 'btc'\n",
            NoEnv({{"KESTREL_ALERTS_HEARTBEAT_PING_KEY", "ping-key-22"}}));
        ASSERT_OK(cfg);
    });
    EXPECT_NE(missing_discord.find("no discord_webhook_url"), std::string::npos)
        << missing_discord;

    // Heartbeat interval without heartbeat_slug: warns clearly.
    const std::string missing_slug = capture([] {
        auto cfg = config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) +
                "\n[alerts]\nheartbeat_interval_ms = 60000\n",
            NoEnv());
        ASSERT_OK(cfg);
    });
    EXPECT_NE(missing_slug.find("without heartbeat_slug"), std::string::npos)
        << missing_slug;

    // Report-only config (`[alerts] name` + `report_webhook_url`, no
    // `discord_webhook_url`): no spurious missing-Discord warning.
    const std::string report_url = "https://discord.com/api/webhooks/9/rep-tok";
    const std::string report_only = capture([&] {
        auto cfg = config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) + "\n[alerts]\nname = 'cpp-dev'\n",
            NoEnv({{"KESTREL_ALERTS_REPORT_WEBHOOK_URL", report_url}}));
        ASSERT_OK(cfg);
    });
    EXPECT_EQ(report_only, "");

    // `lifecycle` applies only to `discord_webhook_url`, so setting it
    // alongside `report_webhook_url` alone still warns.
    const std::string report_with_lifecycle = capture([&] {
        auto cfg = config::KrakenConfiguration::Parse(
            std::string(kKrakenToml) + "\n[alerts]\nlifecycle = true\n",
            NoEnv({{"KESTREL_ALERTS_REPORT_WEBHOOK_URL", report_url}}));
        ASSERT_OK(cfg);
    });
    EXPECT_NE(report_with_lifecycle.find("no discord_webhook_url"),
              std::string::npos)
        << report_with_lifecycle;
}

TEST(Config, AlertsValidateHeartbeatFieldsWithoutEchoingSecrets) {
    for (const std::string& bad_key :
         {std::string(""), std::string("bad/secret-key"),
          std::string("bad space"), std::string(129, 'k')}) {
        auto cfg = config::KrakenConfiguration::Parse(
            kKrakenToml,
            NoEnv({{"KESTREL_ALERTS_HEARTBEAT_PING_KEY", bad_key}}));
        ASSERT_FALSE(cfg.has_value()) << bad_key;
        if (!bad_key.empty()) {
            EXPECT_EQ(cfg.error().message.find(bad_key), std::string::npos);
        }
    }

    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-alerts-hb-bad-sec";
    std::filesystem::create_directories(dir);
    {
        std::ofstream(dir / "secrets.toml")
            << "[alerts]\nheartbeat_ping_key = 42\n";
    }
    std::filesystem::permissions(dir / "secrets.toml",
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write);
    auto o = NoEnv();
    o.base_dir = dir;
    auto non_string = config::KrakenConfiguration::Parse(kKrakenToml, o);
    std::filesystem::remove_all(dir);
    EXPECT_FALSE(non_string.has_value());

    for (const std::string& bad :
         {std::string("heartbeat_slug = ''"),
          std::string("heartbeat_slug = 'Upper'"),
          std::string("heartbeat_slug = 'a/b'"),
          "heartbeat_slug = '" + std::string(101, 'a') + "'",
          std::string("heartbeat_slug = 7"),
          std::string("heartbeat_interval_ms = 4999"),
          std::string("heartbeat_interval_ms = 3600001"),
          std::string("heartbeat_interval_ms = 5000.5"),
          std::string("heartbeat_interval_ms = '5000'"),
          std::string("heartbeat_base_url = 'http://hc-ping.com'"),
          std::string("heartbeat_base_url = 'https://'"),
          std::string("heartbeat_base_url = 'https://u:p@hc-ping.com'"),
          std::string("heartbeat_base_url = 'https://hc-ping.com?x=1'"),
          std::string("heartbeat_base_url = 'https://hc-ping.com#frag'"),
          std::string("heartbeat_base_url = 'https://hc-ping.com//p'"),
          std::string("heartbeat_base_url = 'https://hc-ping.com//'"),
          std::string("heartbeat_base_url = 'https://hc-ping.com:0'"),
          std::string("heartbeat_base_url = 'https://hc-ping.com:65536'"),
          std::string("heartbeat_base_url = 'https://[deadbeef]'"),
          std::string("heartbeat_base_url = 'https://[not_an_ip!]'")}) {
        EXPECT_FALSE(
            config::KrakenConfiguration::Parse(
                std::string(kKrakenToml) + "\n[alerts]\n" + bad + "\n", NoEnv())
                .has_value())
            << bad;
    }
}

TEST(Config, AlertsRefuseUnknownAndMistypedKeys) {
    for (const char* body : {"enabld = true", "enabled = 1",
                             "lifecycle = 'yes'", "name = ''", "name = 3"}) {
        EXPECT_FALSE(
            config::KrakenConfiguration::Parse(
                std::string(kKrakenToml) + "\n[alerts]\n" + body + "\n",
                NoEnv())
                .has_value())
            << body;
    }
}

TEST(Config, AlertsAreNamedAfterTheConfigFile) {
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-alerts-name-test";
    std::filesystem::create_directories(dir);
    const auto path = dir / "btc-turtle-paper.toml";
    {
        std::ofstream(path) << kKrakenToml;
    }
    auto cfg = config::LoadConfiguration(path);
    std::filesystem::remove_all(dir);
    ASSERT_OK(cfg);
    EXPECT_EQ((*cfg)->GetAlerts().name, "btc-turtle-paper");
}

TEST(Config, SchwabSettings) {
    auto cfg = config::SchwabConfiguration::Parse(
        "[general]\nprovider='schwab'\nsymbols=['aapl','MSFT']\n[schwab]"
        "\ntoken_file='tok.json'",
        NoEnv());
    ASSERT_OK(cfg);
    EXPECT_EQ(cfg->GetSymbols().front(), "AAPL");
    EXPECT_EQ(cfg->TokenFile().filename(), "tok.json");
    EXPECT_FALSE(cfg->ExtendedHours());

    const std::string base = "[general]\nprovider='schwab'\nsymbols=['SPY']\n";
    auto extended = config::SchwabConfiguration::Parse(
        base + "[schwab]\nextended_hours=true\n", NoEnv());
    ASSERT_OK(extended);
    EXPECT_TRUE(extended->ExtendedHours());
    EXPECT_FALSE(config::SchwabConfiguration::Parse(
                     base + "[schwab]\nextended_hours='yes'\n", NoEnv())
                     .has_value());

    EXPECT_EQ(cfg->TakeoverReconnect(), std::chrono::milliseconds(0));
    auto reconnect = config::SchwabConfiguration::Parse(
        base + "[schwab]\ntakeover_reconnect_ms=300000\n", NoEnv());
    ASSERT_OK(reconnect);
    EXPECT_EQ(reconnect->TakeoverReconnect(), std::chrono::minutes(5));
    EXPECT_FALSE(config::SchwabConfiguration::Parse(
                     base + "[schwab]\ntakeover_reconnect_ms=-1\n", NoEnv())
                     .has_value());

    EXPECT_TRUE(cfg->AccountNumber().empty());
    auto account = config::SchwabConfiguration::Parse(
        base + "[schwab]\naccount_number='12345678'\n", NoEnv());
    ASSERT_OK(account);
    EXPECT_EQ(account->AccountNumber(), "12345678");
    EXPECT_FALSE(config::SchwabConfiguration::Parse(
                     base + "[schwab]\naccount_number=12345678\n", NoEnv())
                     .has_value());

    EXPECT_TRUE(cfg->LiveTrading());
    auto off = config::SchwabConfiguration::Parse(
        base + "[schwab]\nlive_trading=false\n", NoEnv());
    ASSERT_OK(off);
    EXPECT_FALSE(off->LiveTrading());
    EXPECT_FALSE(config::SchwabConfiguration::Parse(
                     base + "[schwab]\nlive_trading='yes'\n", NoEnv())
                     .has_value());
}

TEST(Config, DatabentoSettingsAndCredentials) {
    const std::string base =
        "[general]\nprovider='databento'\nsymbols=['spy','brk.b']\n";
    auto cfg = config::DatabentoConfiguration::Parse(base, NoEnv());
    ASSERT_OK(cfg);
    EXPECT_EQ(cfg->GetProvider(), config::Provider::kDatabento);
    EXPECT_EQ(cfg->GetSymbols(), (std::vector<types::Symbol>{"SPY", "BRK.B"}));
    EXPECT_EQ(cfg->Dataset(), "EQUS.MINI");
    EXPECT_EQ(cfg->Venue(), "databento");
    EXPECT_EQ(cfg->RestUrl(), "https://hist.databento.com");
    EXPECT_FALSE(cfg->ExtendedHours());
    EXPECT_FALSE(cfg->Credentials().has_value());
    auto default_ds = CreateDataSource(*cfg);
    ASSERT_OK(default_ds);
    EXPECT_EQ((*default_ds)->Name(), "databento");

    auto custom = config::DatabentoConfiguration::Parse(
        base +
            "[databento]\ndataset='XNAS.ITCH'\nvenue='databento-equs'\n"
            "rest_url='https://example.test'\nextended_hours=true\n",
        NoEnv({{"KESTREL_DATABENTO_API_KEY", "db-secret"}}));
    ASSERT_OK(custom);
    EXPECT_EQ(custom->Dataset(), "XNAS.ITCH");
    EXPECT_EQ(custom->Venue(), "databento-equs");
    EXPECT_EQ(custom->RestUrl(), "https://example.test");
    EXPECT_TRUE(custom->ExtendedHours());
    ASSERT_TRUE(custom->Credentials().has_value());
    EXPECT_EQ(custom->Credentials()->api_key, "db-secret");
    auto custom_ds = CreateDataSource(*custom);
    ASSERT_OK(custom_ds);
    EXPECT_EQ((*custom_ds)->Name(), "databento-equs");
    auto custom_components = CreateComponents(*custom);
    ASSERT_OK(custom_components);
    EXPECT_EQ(custom_components->data_source->Name(), "databento-equs");

    // Secrets in the main file, empty/whitespace venue, and unknown keys fail.
    EXPECT_FALSE(config::DatabentoConfiguration::Parse(
                     base + "[databento]\napi_key='leaked'\n", NoEnv())
                     .has_value());
    EXPECT_FALSE(config::DatabentoConfiguration::Parse(
                     base + "[databento]\ndataset=''\n", NoEnv())
                     .has_value());
    for (const char* bad_venue :
         {"venue=''", "venue='   '", "venue=\"\\t\"", "venue='databento equs'",
          "venue=42", "venue='kraken'", "venue='SCHWAB'", "venue='BinanceUS'",
          "venue='paper'"}) {
        EXPECT_FALSE(config::DatabentoConfiguration::Parse(
                         base + "[databento]\n" + bad_venue + "\n", NoEnv())
                         .has_value())
            << bad_venue;
    }
    EXPECT_FALSE(config::DatabentoConfiguration::Parse(
                     base + "[databento]\nextended_hours='yes'\n", NoEnv())
                     .has_value());
    EXPECT_FALSE(config::DatabentoConfiguration::Parse(
                     base + "[databento]\nunknown_key=1\n", NoEnv())
                     .has_value());

    // Paper components build without credentials; live mode is refused.
    ASSERT_OK(CreateComponents(*cfg));
    auto live = config::DatabentoConfiguration::Parse(
        "[general]\nprovider='databento'\nmode='live'\nsymbols=['SPY']\n",
        NoEnv());
    ASSERT_OK(live);
    auto live_components = CreateComponents(*live);
    ASSERT_FALSE(live_components.has_value());
    EXPECT_EQ(live_components.error().category,
              types::ErrorCategory::kNotImplemented);
}

TEST(Config, IbkrSettings) {
    const std::string base =
        "[general]\nprovider='ibkr'\nsymbols=['nq','es']\n";
    auto cfg = config::IbkrConfiguration::Parse(base, NoEnv());
    ASSERT_OK(cfg);
    EXPECT_EQ(cfg->GetProvider(), config::Provider::kIbkr);
    EXPECT_EQ(cfg->GetSymbols(), (std::vector<types::Symbol>{"NQ", "ES"}));
    EXPECT_EQ(cfg->Host(), "127.0.0.1");
    EXPECT_EQ(cfg->Port(), 4002);
    EXPECT_EQ(cfg->ClientId(), 1);
    EXPECT_EQ(cfg->Exchange(), "CME");
    EXPECT_EQ(cfg->Currency(), "USD");
    EXPECT_EQ(cfg->RollDaysBeforeExpiry(), 8);
    EXPECT_FALSE(cfg->ExtendedHours());
    EXPECT_FALSE(cfg->DelayedData());
    auto ds = CreateDataSource(*cfg);
    ASSERT_OK(ds);
    EXPECT_EQ((*ds)->Name(), "ibkr");

    auto custom = config::IbkrConfiguration::Parse(
        base +
            "[ibkr]\nhost='gateway.local'\nport=4001\nclient_id=12\n"
            "exchange='cbot'\nroll_days_before_expiry=5\nextended_hours=true\n"
            "market_data='delayed'\n",
        NoEnv());
    ASSERT_OK(custom);
    EXPECT_EQ(custom->Host(), "gateway.local");
    EXPECT_EQ(custom->Port(), 4001);
    EXPECT_EQ(custom->ClientId(), 12);
    EXPECT_EQ(custom->Exchange(), "CBOT");
    EXPECT_EQ(custom->RollDaysBeforeExpiry(), 5);
    EXPECT_TRUE(custom->ExtendedHours());
    EXPECT_TRUE(custom->DelayedData());

    for (const char* bad :
         {"port=0", "port=70000", "port='4002'", "client_id=-1",
          "roll_days_before_expiry=61", "market_data='snapshot'",
          "extended_hours='yes'", "host=''", "exchange=''", "unknown_key=1",
          "api_key='x'"}) {
        EXPECT_FALSE(config::IbkrConfiguration::Parse(
                         base + "[ibkr]\n" + bad + "\n", NoEnv())
                         .has_value())
            << bad;
    }

    // Paper components build; live mode is refused until IBKR orders exist.
    ASSERT_OK(CreateComponents(*cfg));
    auto live = config::IbkrConfiguration::Parse(
        "[general]\nprovider='ibkr'\nmode='live'\nsymbols=['NQ']\n", NoEnv());
    ASSERT_OK(live);
    auto live_components = CreateComponents(*live);
    ASSERT_FALSE(live_components.has_value());
    EXPECT_EQ(live_components.error().category,
              types::ErrorCategory::kNotImplemented);

    EXPECT_FALSE(config::DatabentoConfiguration::Parse(
                     "[general]\nprovider='databento'\nsymbols=['SPY']\n"
                     "[databento]\nvenue='ibkr'\n",
                     NoEnv())
                     .has_value());
}

TEST(Config, LoadConfigurationDispatchesOnProvider) {
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-config-dispatch";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "c.toml")
        << "[general]\nprovider='binanceus'\nsymbols=['BTC/USD']\n";
    auto cfg = config::LoadConfiguration(dir / "c.toml");
    ASSERT_OK(cfg);
    EXPECT_EQ((*cfg)->GetProvider(), config::Provider::kBinanceUS);
    EXPECT_FALSE(config::LoadConfiguration(dir / "missing.toml").has_value());
    std::filesystem::remove_all(dir);
}

TEST(Factory, LiveModeWithoutCredentialsFailsClosed) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nmode='live'\nsymbols=['BTC/USD']", NoEnv());
    ASSERT_OK(cfg);
    auto components = CreateComponents(*cfg);
    ASSERT_FALSE(components.has_value());
    EXPECT_EQ(components.error().category, types::ErrorCategory::kAuth);
}

TEST(Factory, LiveModeBuildsTheProviderVenue) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nmode='live'\nsymbols=['BTC/USD']",
        NoEnv({{"KESTREL_BINANCEUS_API_KEY", "k"},
               {"KESTREL_BINANCEUS_API_SECRET", "s"}}));
    ASSERT_OK(cfg);
    auto components = CreateComponents(*cfg);
    ASSERT_OK(components);
    EXPECT_EQ(components->venue->Name(), "binanceus");
    // No call on the venue: it would go to the real exchange. Its behaviour is
    // tested against a fake HTTP client in binanceus_trading_venue_test.cpp.

    auto kraken = config::KrakenConfiguration::Parse(
        "[general]\nprovider='kraken'\nmode='live'\nsymbols=['BTC/USD']\n"
        "[kraken]\nrest_url='https://api.kraken.test'\n"
        "ws_auth_url='wss://ws-auth.kraken.test/v2'\n",
        NoEnv({{"KESTREL_KRAKEN_API_KEY", "k"},
               {"KESTREL_KRAKEN_API_SECRET", "c2VjcmV0"}}));
    ASSERT_OK(kraken);
    auto kraken_components = CreateComponents(*kraken);
    ASSERT_OK(kraken_components);
    EXPECT_EQ(kraken_components->venue->Name(), "kraken");

    auto kraken_no_creds = config::KrakenConfiguration::Parse(
        "[general]\nprovider='kraken'\nmode='live'\nsymbols=['BTC/USD']",
        NoEnv());
    ASSERT_OK(kraken_no_creds);
    EXPECT_EQ(CreateComponents(*kraken_no_creds).error().category,
              types::ErrorCategory::kAuth);
}

TEST(Factory, PaperModeBuildsThePaperVenueWithoutStartingStreams) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nmode='paper'\nsymbols=['BTC/USD']", NoEnv());
    ASSERT_OK(cfg);
    auto components = CreateComponents(*cfg);
    ASSERT_OK(components);
    EXPECT_EQ(components->venue->Name(), "paper");
}

std::string WithTables(const std::string& tables, const char* mode = "paper") {
    return std::string("[general]\nmode='") + mode +
           "'\nsymbols=['BTC/USD','ETH/USD']\n" + tables;
}

TEST(Config, RiskSectionIsParsedIntoLimits) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables("[risk]\nmax_order_notional='1000'\n"
                   "max_position_notional=5000\nmax_open_orders=3\n"
                   "max_orders_per_minute=10\nmax_daily_loss=250.5\n"
                   "allowed_symbols=['btc-usd']\nmax_price_age_ms=5000\n"),
        NoEnv());
    ASSERT_OK(cfg);
    ASSERT_TRUE(cfg->GetRiskLimits().has_value());
    const auto& r = *cfg->GetRiskLimits();
    EXPECT_EQ(r.max_order_notional, D("1000"));
    EXPECT_EQ(r.max_position_notional, D("5000"));
    EXPECT_EQ(r.max_open_orders, 3u);
    EXPECT_EQ(r.max_orders_per_minute, 10u);
    EXPECT_EQ(r.max_daily_loss, D("250.5"));
    EXPECT_EQ(r.allowed_symbols, std::set<types::Symbol>{"BTC/USD"});
    EXPECT_EQ(r.max_price_age, std::chrono::milliseconds(5000));
}

TEST(Config, RiskSectionRejectsTyposAndBadValues) {
    for (const char* bad :
         {"[risk]\nmax_order_notinal='1'\n",
          "[risk]\nmax_order_notional='-1'\n", "[risk]\nmax_order_notional=0\n",
          "[risk]\nmax_open_orders=0\n", "[risk]\nmax_open_orders='3'\n",
          "[risk]\nallowed_symbols='BTC/USD'\n",
          "[risk]\nmax_symbol_share=1.5\n", "[risk]\nmax_symbol_share=0\n",
          "[risk]\nmax_quote_age_ms=0\n",
          "[risk]\nmax_loss_per_position='-5'\n"}) {
        EXPECT_FALSE(
            config::BinanceUSConfiguration::Parse(WithTables(bad), NoEnv())
                .has_value())
            << bad;
    }
}

TEST(Config, RiskSectionParsesTheStrategyLimits) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables("[risk]\nmax_orders_per_day=20\n"
                   "max_consecutive_losses=3\nmax_drawdown='400'\n"),
        NoEnv());
    ASSERT_OK(cfg);
    const auto& r = *cfg->GetRiskLimits();
    EXPECT_EQ(r.max_orders_per_day, 20u);
    EXPECT_EQ(r.max_consecutive_losses, 3u);
    EXPECT_EQ(r.max_drawdown, D("400"));
}

TEST(Config, RiskSectionParsesThePortfolioAndClosingLimits) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables("[risk]\nmax_total_notional='5000'\nmax_symbol_share=0.4\n"
                   "max_drawdown_close='600'\nmax_loss_per_position='150'\n"
                   "max_quote_age_ms=60000\n"),
        NoEnv());
    ASSERT_OK(cfg);
    const auto& r = *cfg->GetRiskLimits();
    EXPECT_EQ(r.max_total_notional, D("5000"));
    EXPECT_EQ(r.max_symbol_share, D("0.4"));
    EXPECT_EQ(r.max_drawdown_close, D("600"));
    EXPECT_EQ(r.max_loss_per_position, D("150"));
    EXPECT_EQ(r.max_quote_age, std::chrono::milliseconds(60000));

    auto merged = config::BinanceUSConfiguration::Parse(
        WithTables("[risk]\nmax_symbol_share=0.4\n"
                   "[risk.breakout]\nmax_symbol_share=0.2\n"
                   "max_loss_per_position='50'\n"),
        NoEnv());
    ASSERT_OK(merged);
    const auto breakout = merged->GetRiskLimits("breakout");
    EXPECT_EQ(breakout->max_symbol_share, D("0.2"));
    EXPECT_EQ(breakout->max_loss_per_position, D("50"));
}

TEST(Config, PerStrategyRiskOverridesTheGlobalLimitsKeyByKey) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables("[risk]\nmax_order_notional='1000'\nmax_open_orders=5\n"
                   "allowed_symbols=['BTC/USD','ETH/USD']\n"
                   "[risk.ma_crossover]\nmax_open_orders=1\n"
                   "max_orders_per_day=6\nallowed_symbols=['BTC/USD']\n"),
        NoEnv());
    ASSERT_OK(cfg);
    // The global limits are untouched.
    EXPECT_EQ(cfg->GetRiskLimits()->max_open_orders, 5u);
    EXPECT_FALSE(cfg->GetRiskLimits()->max_orders_per_day.has_value());

    const auto sma = cfg->GetRiskLimits("ma_crossover");
    ASSERT_TRUE(sma.has_value());
    EXPECT_EQ(sma->max_order_notional, D("1000"));  // inherited
    EXPECT_EQ(sma->max_open_orders, 1u);            // overridden
    EXPECT_EQ(sma->max_orders_per_day, 6u);         // added
    EXPECT_EQ(sma->allowed_symbols, std::set<types::Symbol>{"BTC/USD"});

    // A strategy without a section gets the global limits.
    EXPECT_EQ(cfg->GetRiskLimits("other")->max_open_orders, 5u);
}

TEST(Config, PerStrategyRiskWorksWithoutAGlobalSection) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables("[risk.ma_crossover]\nmax_open_orders=2\n"), NoEnv());
    ASSERT_OK(cfg);
    EXPECT_FALSE(cfg->GetRiskLimits().has_value());
    EXPECT_EQ(cfg->GetRiskLimits("ma_crossover")->max_open_orders, 2u);
    EXPECT_FALSE(cfg->GetRiskLimits("other").has_value());
}

TEST(Config, PerStrategyRiskIsCheckedLikeTheGlobalSection) {
    for (const char* bad :
         {"[risk.ma_crossover]\nmax_open_ordrs=1\n",
          "[risk.ma_crossover]\nmax_open_orders=0\n",
          "[risk.ma_crossover.deeper]\nmax_open_orders=1\n"}) {
        auto cfg =
            config::BinanceUSConfiguration::Parse(WithTables(bad), NoEnv());
        EXPECT_FALSE(cfg.has_value()) << bad;
    }
}

TEST(Factory, ResolveRiskLimitsRefusesAnUnknownStrategySection) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables("[risk]\nmax_open_orders=5\n"
                   "[risk.sma_crosover]\nmax_open_orders=1\n"),
        NoEnv());
    ASSERT_OK(cfg);
    auto limits = ResolveRiskLimits("ma_crossover", *cfg);
    ASSERT_FALSE(limits.has_value());
    EXPECT_EQ(limits.error().category, types::ErrorCategory::kInvalidArgument);

    auto good = config::BinanceUSConfiguration::Parse(
        WithTables("[risk]\nmax_open_orders=5\n"
                   "[risk.ma_crossover]\nmax_open_orders=1\n"),
        NoEnv());
    ASSERT_OK(good);
    auto resolved = ResolveRiskLimits("ma_crossover", *good);
    ASSERT_OK(resolved);
    EXPECT_EQ((*resolved)->max_open_orders, 1u);
}

TEST(Factory, ManualOrdersKeepOnlyTheLimitsOneOrderCanTrip) {
    EXPECT_FALSE(ManualOrderLimits(std::nullopt));
    trading::RiskLimits losses;
    losses.max_daily_loss = types::Decimal::FromInt(100);
    losses.max_orders_per_minute = 5;
    EXPECT_FALSE(ManualOrderLimits(losses));  // none applies to one order

    trading::RiskLimits all = losses;
    all.allowed_symbols = {"BTC/USDT"};
    all.max_order_notional = types::Decimal::FromInt(50);
    all.max_position_notional = types::Decimal::FromInt(500);
    all.max_open_orders = 3;
    all.max_drawdown = types::Decimal::FromInt(10);
    all.max_price_age = std::chrono::milliseconds(5000);
    all.max_total_notional = types::Decimal::FromInt(900);
    all.max_symbol_share = types::Decimal(5, 1);
    all.max_loss_per_position = types::Decimal::FromInt(20);
    all.max_quote_age = std::chrono::milliseconds(60000);
    const auto manual = ManualOrderLimits(all);
    ASSERT_TRUE(manual);
    EXPECT_EQ(manual->allowed_symbols, all.allowed_symbols);
    EXPECT_EQ(manual->max_order_notional, all.max_order_notional);
    EXPECT_EQ(manual->max_position_notional, all.max_position_notional);
    EXPECT_EQ(manual->max_open_orders, all.max_open_orders);
    EXPECT_EQ(manual->max_price_age, all.max_price_age);
    EXPECT_FALSE(manual->max_daily_loss);
    EXPECT_FALSE(manual->max_orders_per_minute);
    EXPECT_FALSE(manual->max_drawdown);
    EXPECT_EQ(manual->max_total_notional, all.max_total_notional);
    EXPECT_EQ(manual->max_symbol_share, all.max_symbol_share);
    EXPECT_FALSE(manual->max_loss_per_position);
    EXPECT_FALSE(manual->max_quote_age);
}

TEST(Config, EmptyOrMissingRiskMeansNoLimits) {
    auto none = config::BinanceUSConfiguration::Parse(WithTables(""), NoEnv());
    ASSERT_OK(none);
    EXPECT_FALSE(none->GetRiskLimits().has_value());
    auto empty =
        config::BinanceUSConfiguration::Parse(WithTables("[risk]\n"), NoEnv());
    ASSERT_OK(empty);
    EXPECT_FALSE(empty->GetRiskLimits().has_value());
}

TEST(Config, StrategyParametersKeepTheirText) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables("[strategy]\nsymbol='BTC/USD'\nfast_period=5\n"
                   "quantity=0.01\n"),
        NoEnv());
    ASSERT_OK(cfg);
    EXPECT_EQ(cfg->GetStrategyParams().at("symbol"), "BTC/USD");
    EXPECT_EQ(cfg->GetStrategyParams().at("fast_period"), "5");
    EXPECT_EQ(cfg->GetStrategyParams().at("quantity"), "0.01");
    EXPECT_FALSE(config::BinanceUSConfiguration::Parse(
                     WithTables("[strategy]\nsymbol=['a']\n"), NoEnv())
                     .has_value());
    // An array of whole numbers is joined with commas.
    auto list = config::BinanceUSConfiguration::Parse(
        WithTables("[strategy]\nlookbacks=[5, 10, 360]\n"), NoEnv());
    ASSERT_OK(list);
    EXPECT_EQ(list->GetStrategyParams().at("lookbacks"), "5,10,360");
    EXPECT_FALSE(config::BinanceUSConfiguration::Parse(
                     WithTables("[strategy]\nlookbacks=[5, 1.5]\n"), NoEnv())
                     .has_value());
    EXPECT_FALSE(config::BinanceUSConfiguration::Parse(
                     WithTables("[strategy]\nlookbacks=[[5]]\n"), NoEnv())
                     .has_value());
}

TEST(Factory, CreateStrategyBuildsTrendEnsembleFromParameters) {
    auto make = [](const std::string& params) {
        auto cfg = config::BinanceUSConfiguration::Parse(
            WithTables("[strategy]\n" + params), NoEnv());
        if (!cfg) {
            return types::Result<std::unique_ptr<strategy::Strategy>>(
                std::unexpected(cfg.error()));
        }
        return CreateStrategy("trend_ensemble", *cfg);
    };
    auto defaults = make("");
    ASSERT_OK(defaults);
    const auto needs = (*defaults)->Needs();
    EXPECT_EQ(needs.symbols,
              (std::vector<types::Symbol>{"BTC/USD", "ETH/USD"}));
    EXPECT_EQ(needs.warmup_bars, 1081u);  // 3 x the 360-day channel, + 1
    auto shorter = make(
        "lookbacks=[5, 20]\nvol_bars=30\ntarget_vol=0.5\nmax_weight=0.5\n"
        "rebalance_threshold=0.1\ninvest_fraction=0.9\n"
        "adopt_holdings=true\n");
    ASSERT_OK(shorter);
    EXPECT_EQ((*shorter)->Needs().warmup_bars, 61u);
    EXPECT_TRUE(make("lookbacks='5,20'\n").has_value());  // the same, as text
    EXPECT_FALSE(make("lookbacks=[5, 0]\n").has_value());
    EXPECT_FALSE(make("lookbacks='5,'\n").has_value());
    EXPECT_FALSE(make("lookbacks=[]\n").has_value());
    EXPECT_FALSE(make("lookbacks=[-5]\n").has_value());
    EXPECT_FALSE(make("lookbacks=[5, 5]\n").has_value());  // a repeat
    EXPECT_FALSE(make("lookbacks=[1]\n").has_value());     // under 2
    EXPECT_FALSE(make("max_weight=2\n").has_value());      // no leverage
    EXPECT_FALSE(make("target_vol=0\n").has_value());
    EXPECT_FALSE(make("vol_bars=1\n").has_value());
    EXPECT_FALSE(make("lookback=5\n").has_value());  // misspelled
    EXPECT_TRUE(make("days_per_year=252\n").has_value());
    EXPECT_FALSE(make("days_per_year=0\n").has_value());
    EXPECT_FALSE(make("timeframe='4h'\ndays_per_year=252\n").has_value());
}

TEST(Factory, CreateStrategyBuildsMaCrossoverFromParameters) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables("[strategy]\nsymbol='eth-usd'\nquantity='0.5'\n"
                   "timeframe='4h'\nfast_period=3\nslow_period=8\n"),
        NoEnv());
    ASSERT_OK(cfg);
    auto strategy = CreateStrategy("ma_crossover", *cfg);
    ASSERT_OK(strategy);
    const auto needs = (*strategy)->Needs();
    EXPECT_EQ(needs.symbols, std::vector<types::Symbol>{"ETH/USD"});
    EXPECT_EQ(needs.bar_timeframes,
              std::vector<types::Timeframe>{types::Timeframe::kH4});
    EXPECT_EQ(needs.warmup_bars, 9u);
}

TEST(Factory, MaCrossoverTakesAnExponentialAverage) {
    auto make = [](const char* average) {
        auto cfg = config::BinanceUSConfiguration::Parse(
            WithTables(
                std::string("[strategy]\nsymbol='eth-usd'\n"
                            "quantity='0.5'\nfast_period=3\nslow_period=8\n") +
                average),
            NoEnv());
        EXPECT_TRUE(cfg.has_value());
        return CreateStrategy("ma_crossover", *cfg);
    };
    auto ema = make("average='ema'\n");
    ASSERT_OK(ema);
    EXPECT_EQ((*ema)->Needs().warmup_bars, 33u);  // 4 * 8 + 1
    auto sma = make("average='sma'\n");
    ASSERT_OK(sma);
    EXPECT_EQ((*sma)->Needs().warmup_bars, 9u);
    EXPECT_FALSE(make("average='wma'\n").has_value());
}

TEST(Factory, CreateStrategyBuildsMeanReversionFromParameters) {
    const std::string base = "[strategy]\nsymbol='BTC/USD'\nquantity='0.1'\n";
    auto make = [&](const std::string& extra) {
        auto cfg = config::BinanceUSConfiguration::Parse(
            WithTables(base + extra), NoEnv());
        EXPECT_TRUE(cfg.has_value());
        return CreateStrategy("mean_reversion", *cfg);
    };
    auto plain = make("");
    ASSERT_OK(plain);
    EXPECT_EQ((*plain)->Name(), "mean_reversion");
    EXPECT_EQ((*plain)->Needs().warmup_bars, 85u);  // 6 * 14 + 1

    auto connors = make(
        "timeframe='1d'\nrsi_period=2\noversold=10\noverbought=90\n"
        "bollinger_period=20\nbollinger_width=2\nexit_sma=5\ntrend_sma=200\n"
        "atr_stop=2.5\natr_bars=14\nmax_hold_bars=10\nflatten_at_close=true\n");
    ASSERT_OK(connors);
    EXPECT_EQ((*connors)->Needs().warmup_bars, 200u);
    EXPECT_EQ((*connors)->Needs().bar_timeframes,
              std::vector<types::Timeframe>{types::Timeframe::kD1});

    EXPECT_FALSE(make("rsi_period=0\n").has_value());
    EXPECT_FALSE(make("oversold=80\noverbought=70\n").has_value());
    EXPECT_FALSE(make("bollinger_period=1\n").has_value());
    EXPECT_FALSE(make("bollinger_width=0\n").has_value());
    EXPECT_FALSE(make("atr_stop=-1\n").has_value());
    EXPECT_FALSE(make("exit_sma=1\n").has_value());
    EXPECT_FALSE(make("unknown_key=1\n").has_value());
}

TEST(Factory, CreateStrategyBuildsSqueezeBreakoutFromParameters) {
    const auto names = StrategyNames();
    EXPECT_NE(std::find(names.begin(), names.end(), "squeeze_breakout"),
              names.end());

    const std::string base = "[strategy]\nsymbol='BTC/USD'\nquantity='0.1'\n";
    auto make = [&](const std::string& extra) {
        auto cfg = config::BinanceUSConfiguration::Parse(
            WithTables(base + extra), NoEnv());
        EXPECT_TRUE(cfg.has_value());
        return CreateStrategy("squeeze_breakout", *cfg);
    };
    auto plain = make("");
    ASSERT_OK(plain);
    EXPECT_EQ((*plain)->Name(), "squeeze_breakout");
    EXPECT_FALSE((*plain)->Needs().state);
    EXPECT_FALSE((*plain)->MayAdopt());
    EXPECT_EQ((*plain)->Needs().warmup_bars, 127u);  // (6 * 20 + 1) + 6

    auto custom = make(
        "timeframe='15m'\nbb_period=10\nbb_width=2.5\nkc_ema_period=30\n"
        "kc_atr_period=10\nkc_multiplier=1.25\nsqueeze_bars=4\ntrend_sma=200\n"
        "atr_stop=2.0\nmax_hold_bars=12\nflatten_at_close=true\n");
    ASSERT_OK(custom);
    EXPECT_EQ((*custom)->Needs().warmup_bars, 200u);
    EXPECT_EQ((*custom)->Needs().bar_timeframes,
              std::vector<types::Timeframe>{types::Timeframe::kM15});

    EXPECT_FALSE(make("bb_period=1\n").has_value());
    EXPECT_FALSE(make("bb_width=0\n").has_value());
    EXPECT_FALSE(make("kc_ema_period=0\n").has_value());
    EXPECT_FALSE(make("kc_atr_period=0\n").has_value());
    EXPECT_FALSE(make("kc_multiplier=0\n").has_value());
    EXPECT_FALSE(make("squeeze_bars=0\n").has_value());
    EXPECT_FALSE(make("trend_sma=1\n").has_value());
    EXPECT_FALSE(make("atr_stop=-1\n").has_value());
    EXPECT_FALSE(make("unknown_key=1\n").has_value());
}

TEST(Factory, CreateStrategyBuildsNoiseBreakoutFromParameters) {
    const auto names = StrategyNames();
    EXPECT_NE(std::find(names.begin(), names.end(), "noise_breakout"),
              names.end());

    const std::string base = "[strategy]\nsymbol='BTC/USD'\n";
    auto make = [&](const std::string& extra) {
        auto cfg = config::BinanceUSConfiguration::Parse(
            WithTables(base + extra), NoEnv());
        EXPECT_TRUE(cfg.has_value());
        return CreateStrategy("noise_breakout", *cfg);
    };
    auto plain = make("quantity='10'\n");
    ASSERT_OK(plain);
    EXPECT_EQ((*plain)->Name(), "noise_breakout");
    EXPECT_TRUE((*plain)->Needs().state);
    EXPECT_EQ((*plain)->Needs().symbols, std::vector<types::Symbol>{"BTC/USD"});
    EXPECT_EQ((*plain)->Needs().bar_timeframes,
              std::vector<types::Timeframe>{types::Timeframe::kM5});
    EXPECT_EQ((*plain)->Needs().warmup_bars, 1248u);  // 16 sessions of 78

    // The bar, the warmup and every rule come from the configuration.
    auto custom = make(
        "timeframe='15m'\nrisk_per_trade='10'\nquantity='25'\n"
        "direction='long'\nsma_bars=20\nbreakout_bars=10\ner_bars=30\n"
        "min_er=0.5\nnoise_days=10\natr_bars=20\natr_stop=1.5\n"
        "trail_atr=3\nentry_after_open_minutes=30\n"
        "entry_before_close_minutes=90\nexit_before_close_minutes=15\n"
        "warmup_bars=500\n");
    ASSERT_OK(custom);
    EXPECT_EQ((*custom)->Needs().warmup_bars, 500u);
    EXPECT_EQ((*custom)->Needs().bar_timeframes,
              std::vector<types::Timeframe>{types::Timeframe::kM15});
    // The default follows the timeframe and noise_days: 12 sessions of 26.
    auto quarter = make("quantity='1'\ntimeframe='15m'\nnoise_days=10\n");
    ASSERT_OK(quarter);
    EXPECT_EQ((*quarter)->Needs().warmup_bars, 312u);
    // risk_per_trade makes quantity an optional cap.
    EXPECT_TRUE(make("risk_per_trade='10'\n").has_value());

    EXPECT_FALSE(make("").has_value());  // neither quantity nor risk
    EXPECT_FALSE(make("quantity='1'\nwarmup_bars=20\n").has_value());
    EXPECT_FALSE(make("quantity='1'\ntimeframe='1d'\n").has_value());
    EXPECT_FALSE(make("quantity='1'\ndirection='up'\n").has_value());
    EXPECT_FALSE(make("quantity='1'\nsma_bars=1\n").has_value());
    EXPECT_FALSE(make("quantity='1'\nmin_er=1\n").has_value());
    EXPECT_FALSE(make("quantity='1'\natr_stop=0\n").has_value());
    EXPECT_FALSE(make("quantity='1'\ntrail_atr=-1\n").has_value());
    EXPECT_FALSE(make("quantity='1'\nrisk_per_trade=-1\n").has_value());
    EXPECT_FALSE(
        make("quantity='1'\nentry_before_close_minutes=2\n").has_value());
    EXPECT_FALSE(make("quantity='1'\nunknown_key=1\n").has_value());
}

TEST(Factory, MarketMakerProtectionRulesAreOptIn) {
    const std::string base =
        "[strategy]\nsymbol='BTC/USD'\nquantity='0.05'\n"
        "half_spread_bps=2\nmax_inventory='0.5'\n";
    auto make = [&](const std::string& extra) {
        auto cfg = config::BinanceUSConfiguration::Parse(
            WithTables(base + extra), NoEnv());
        EXPECT_TRUE(cfg.has_value());
        return CreateStrategy("market_maker", *cfg);
    };
    EXPECT_TRUE(make("").has_value());
    EXPECT_TRUE(make("stop_loss=true\nstop_loss_bps=25\nloss_cap=true\n"
                     "loss_cap_amount='3'\nspike_standdown=false\n"
                     "cooldown_ms=60000\n")
                    .has_value());
    // An enabled rule needs its amount; a bad flag or a typo is an error.
    EXPECT_FALSE(make("loss_cap=true\n").has_value());
    EXPECT_FALSE(make("stop_loss='yes'\n").has_value());
    EXPECT_FALSE(make("stop_los=true\n").has_value());
    // Queue position.
    EXPECT_TRUE(make("keep_at_touch=true\ntouch='join'\n").has_value());
    EXPECT_TRUE(make("touch='improve'\n").has_value());
    EXPECT_FALSE(make("touch='best'\n").has_value());
    auto quiet = make("quiet_pull_ms=2000\n");
    ASSERT_OK(quiet);
    EXPECT_EQ((*quiet)->Needs().timer_interval, std::chrono::milliseconds(500));
    EXPECT_FALSE(make("quiet_pull_ms=-1\n").has_value());
    EXPECT_TRUE(
        make("skew_bps=4\nskew_power=2\nskew_age_ms=600000\n").has_value());
    EXPECT_FALSE(make("skew_power=0.5\n").has_value());
    EXPECT_TRUE(make("levels=3\nlevel_step_bps=4\n").has_value());
    EXPECT_FALSE(make("levels=0\n").has_value());
    EXPECT_FALSE(make("levels=11\n").has_value());
}

TEST(Factory, MarketMakerVolatilityScalingIsOptIn) {
    const std::string base =
        "[strategy]\nsymbol='BTC/USD'\nquantity='0.05'\n"
        "half_spread_bps=2\nmax_inventory='0.5'\n";
    auto make = [&](const std::string& extra) {
        auto cfg = config::BinanceUSConfiguration::Parse(
            WithTables(base + extra), NoEnv());
        EXPECT_TRUE(cfg.has_value());
        return CreateStrategy("market_maker", *cfg);
    };
    EXPECT_TRUE(make("vol_multiplier=0.4\nvol_window_ms=300000\n"
                     "max_half_spread_bps=10\n")
                    .has_value());
    EXPECT_FALSE(make("vol_multiplier=-1\n").has_value());
    EXPECT_FALSE(make("vol_multiplier=1\nvol_window_ms=0\n").has_value());
    EXPECT_FALSE(make("max_half_spread_bps=1\n").has_value());  // under 2
}

TEST(Factory, MarketMakerReadsTheTowardsRequoteThreshold) {
    const std::string base =
        "[strategy]\nsymbol='BTC/USD'\nquantity='0.05'\n"
        "half_spread_bps=2\nmax_inventory='0.5'\nrequote_bps=3\n";
    auto make = [&](const std::string& extra) {
        auto cfg = config::BinanceUSConfiguration::Parse(
            WithTables(base + extra), NoEnv());
        EXPECT_TRUE(cfg.has_value());
        return CreateStrategy("market_maker", *cfg);
    };
    EXPECT_TRUE(make("").has_value());
    EXPECT_TRUE(make("requote_toward_bps=0\n").has_value());
    EXPECT_FALSE(make("requote_toward_bps=-1\n").has_value());
    EXPECT_FALSE(make("requote_toward_bps='x'\n").has_value());
    EXPECT_TRUE(make("microprice_weight=0.5\n").has_value());
    EXPECT_FALSE(make("microprice_weight=2\n").has_value());
    EXPECT_TRUE(
        make("flow_pull_imbalance=0.6\nflow_window_ms=5000\n").has_value());
    EXPECT_FALSE(make("flow_pull_imbalance=1.5\n").has_value());
    EXPECT_FALSE(
        make("flow_pull_imbalance=0.6\nflow_window_ms=0\n").has_value());
}

TEST(Factory, CreateStrategyBuildsBreakoutFromParameters) {
    const std::string base = "[strategy]\nsymbol='BTC/USD'\nquantity='0.1'\n";
    auto make = [&](const std::string& extra) {
        auto cfg = config::BinanceUSConfiguration::Parse(
            WithTables(base + extra), NoEnv());
        EXPECT_TRUE(cfg.has_value());
        return CreateStrategy("breakout", *cfg);
    };
    auto plain = make("");
    ASSERT_OK(plain);
    EXPECT_EQ((*plain)->Name(), "breakout");
    EXPECT_EQ((*plain)->Needs().warmup_bars, 4u);  // NR4
    auto range = make(
        "timeframe='30m'\nsetup='range'\nrange_bars=20\nconfirm='closes'\n"
        "confirm_closes=2\nstop_buffer_bps=20\ntarget_multiple=1.5\n"
        "arm_bars=3\nmax_hold_bars=0\ntrend_sma=50\nflatten_at_close=true\n");
    ASSERT_OK(range);
    EXPECT_EQ((*range)->Needs().warmup_bars, 50u);  // the trend SMA's
    EXPECT_EQ((*range)->Needs().bar_timeframes,
              std::vector<types::Timeframe>{types::Timeframe::kM30});
    EXPECT_TRUE(make("setup='inside'\nconfirm='percent'\nconfirm_percent=1\n")
                    .has_value());
    EXPECT_TRUE(make("entry='throwback'\nthrowback_bars=5\n").has_value());
    auto rectangle = make(
        "setup='rectangle'\nrange_bars=30\ntouch_zone=0.15\n"
        "min_touches=3\nshortfall=true\n");
    ASSERT_OK(rectangle);
    EXPECT_EQ((*rectangle)->Needs().warmup_bars, 30u);
    EXPECT_FALSE(make("setup='rectangle'\ntouch_zone=0.5\n").has_value());
    EXPECT_FALSE(make("min_touches=0\n").has_value());
    auto pipe = make("setup='pipe'\ndecline_bars=15\n");
    ASSERT_OK(pipe);
    EXPECT_EQ((*pipe)->Needs().warmup_bars, 17u);  // the look back and two
    EXPECT_FALSE(make("decline_bars=0\n").has_value());
    auto failed =
        make("setup='failed_breakdown'\nrange_bars=20\nreclaim_bars=2\n");
    ASSERT_OK(failed);
    EXPECT_EQ((*failed)->Needs().warmup_bars, 23u);  // range, break, newest
    EXPECT_FALSE(make("reclaim_bars=0\n").has_value());
    auto triple = make("setup='triple_bottom'\nrange_bars=60\nswing_bars=3\n");
    ASSERT_OK(triple);
    EXPECT_EQ((*triple)->Needs().warmup_bars, 60u);
    EXPECT_TRUE(make("setup='double_bottom'\n").has_value());
    auto hs = make("setup='inverse_head_shoulders'\nrange_bars=40\n");
    ASSERT_OK(hs);
    EXPECT_EQ((*hs)->Needs().warmup_bars, 40u);
    EXPECT_FALSE(make("setup='inverse_head_shoulders'\nrange_bars=10\n"));
    auto tri = make("setup='symmetrical_triangle'\nrange_bars=30\n");
    ASSERT_OK(tri);
    EXPECT_EQ((*tri)->Needs().warmup_bars, 30u);
    EXPECT_TRUE(make("setup='ascending_triangle'\n").has_value());
    EXPECT_TRUE(make("resting_target=true\n").has_value());
    EXPECT_TRUE(make("direction='short'\nreverse=true\n").has_value());
    EXPECT_FALSE(make("direction='both'\n").has_value());
    auto cup = make("setup='cup_handle'\nrange_bars=120\n");
    ASSERT_OK(cup);
    EXPECT_EQ((*cup)->Needs().warmup_bars, 120u);
    EXPECT_FALSE(make("setup='cup_handle'\nrange_bars=9\n").has_value());
    auto fvg = make("setup='fvg'\n");
    ASSERT_OK(fvg);
    EXPECT_EQ((*fvg)->Needs().warmup_bars, 3u);
    EXPECT_TRUE(make("setup='fair_value_gap'\n").has_value());
    EXPECT_TRUE(make("setup='fvg'\nmin_gap_bps=25\n").has_value());
    EXPECT_FALSE(make("setup='fvg'\nmin_gap_bps=-1\n").has_value());
    EXPECT_FALSE(make("setup='ascending_triangle'\nmin_touches=1\n"));
    EXPECT_FALSE(make("swing_bars=0\n").has_value());
    auto opening =
        make("timeframe='5m'\nsetup='opening_range'\nopening_bars=3\n");
    ASSERT_OK(opening);
    EXPECT_EQ((*opening)->Needs().warmup_bars, 4u);  // and the bar before
    EXPECT_FALSE(make("opening_bars=0\n").has_value());
    EXPECT_FALSE(make("timeframe='1d'\nsetup='opening_range'\n").has_value());
    auto volume = make(
        "confirm='closes'\nvolume_ratio=2\nvolume_bars=30\nbreakeven_r=1\n"
        "trail_bars=5\n");
    ASSERT_OK(volume);
    EXPECT_EQ((*volume)->Needs().warmup_bars, 31u);      // and the newest bar
    EXPECT_FALSE(make("volume_ratio=2\n").has_value());  // a buy-stop
    EXPECT_FALSE(make("confirm='closes'\nvolume_bars=0\n").has_value());
    EXPECT_FALSE(make("breakeven_r=-1\n").has_value());
    auto atr = make("atr_stop=2.5\natr_bars=10\n");
    ASSERT_OK(atr);
    EXPECT_EQ((*atr)->Needs().warmup_bars, 61u);  // 6 * 10 + 1
    EXPECT_FALSE(make("atr_stop=-1\n").has_value());
    EXPECT_FALSE(make("atr_stop=1\natr_bars=0\n").has_value());
    EXPECT_TRUE(make("risk_fraction=0.02\nallocation=5000\n").has_value());
    EXPECT_FALSE(make("risk_fraction=0.11\n").has_value());
    EXPECT_FALSE(make("risk_per_trade=10\nrisk_fraction=0.02\n").has_value());
    EXPECT_FALSE(make("allocation=5000\n").has_value());
    // Unknown words, bad numbers and typos are errors.
    EXPECT_FALSE(make("entry='pullback'\n").has_value());
    EXPECT_FALSE(make("entry='throwback'\nthrowback_bars=0\n").has_value());
    EXPECT_FALSE(make("setup='triangle'\n").has_value());
    EXPECT_FALSE(make("confirm='maybe'\n").has_value());
    EXPECT_FALSE(make("nr_bars=1\n").has_value());
    EXPECT_FALSE(make("target_multiple=-1\n").has_value());
    EXPECT_FALSE(make("trend_sma='x'\n").has_value());
    EXPECT_FALSE(make("stop_bufer_bps=5\n").has_value());
}

TEST(Factory, CreateStrategyRejectsBadInput) {
    auto make = [](const char* strategy_table) {
        auto cfg = config::BinanceUSConfiguration::Parse(
            WithTables(strategy_table), NoEnv());
        EXPECT_TRUE(cfg.has_value());
        return CreateStrategy("ma_crossover", *cfg);
    };
    EXPECT_EQ(make("").error().category,
              types::ErrorCategory::kInvalidArgument);  // no symbol
    EXPECT_FALSE(make("[strategy]\nsymbol='BTC/USD'\n").has_value());  // qty
    EXPECT_FALSE(
        make("[strategy]\nsymbol='SOL/USD'\nquantity=1\n").has_value());
    EXPECT_FALSE(make("[strategy]\nsymbol='BTC/USD'\nquantity=1\n"
                      "fast_perod=3\n")
                     .has_value());
    EXPECT_FALSE(make("[strategy]\nsymbol='BTC/USD'\nquantity=1\n"
                      "fast_period=30\nslow_period=10\n")
                     .has_value());
    EXPECT_FALSE(
        make("[strategy]\nsymbol='BTC/USD'\nquantity=0\n").has_value());
    EXPECT_FALSE(make("[strategy]\nsymbol='BTC/USD'\nquantity=1\n"
                      "timeframe='7x'\n")
                     .has_value());

    auto cfg = config::BinanceUSConfiguration::Parse(WithTables(""), NoEnv());
    ASSERT_OK(cfg);
    EXPECT_EQ(CreateStrategy("nope", *cfg).error().category,
              types::ErrorCategory::kNotFound);
}

// CreateRunner opens the provider connection only after every check below has
// passed, so these need no network.
types::Error RunnerFailure(const config::Configuration& cfg,
                           const std::string& strategy = "ma_crossover") {
    auto runner = CreateRunner(strategy, cfg);
    EXPECT_FALSE(runner.has_value());
    return runner ? types::Error{} : runner.error();
}

TEST(Factory, CreateRunnerRefusesWhatCannotRun) {
    const char* strategy = "[strategy]\nsymbol='BTC/USD'\nquantity='0.01'\n";
    const auto env = NoEnv({{"KESTREL_BINANCEUS_API_KEY", "k"},
                            {"KESTREL_BINANCEUS_API_SECRET", "s"}});

    // Unknown strategy.
    auto paper =
        config::BinanceUSConfiguration::Parse(WithTables(strategy), NoEnv());
    ASSERT_OK(paper);
    EXPECT_EQ(RunnerFailure(*paper, "nope").category,
              types::ErrorCategory::kNotFound);

    // Bad strategy parameters, with the step named.
    auto bad = config::BinanceUSConfiguration::Parse(
        WithTables("[strategy]\nsymbol='BTC/USD'\n"), NoEnv());
    ASSERT_OK(bad);
    EXPECT_NE(RunnerFailure(*bad).message.find("strategy: "),
              std::string::npos);

    // A [risk.<name>] section naming no strategy.
    auto typo = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(strategy) +
                   "[risk.sma_crosover]\nmax_open_orders=1\n"),
        NoEnv());
    ASSERT_OK(typo);
    EXPECT_NE(RunnerFailure(*typo).message.find("risk: "), std::string::npos);

    // Live mode without limits, live Kraken on by default, and live Kraken
    // refused when [kraken] live_trading = false.
    auto live = config::BinanceUSConfiguration::Parse(
        WithTables(strategy, "live"), env);
    ASSERT_OK(live);
    EXPECT_EQ(RunnerFailure(*live).category,
              types::ErrorCategory::kInvalidArgument);
    auto kraken_live = config::KrakenConfiguration::Parse(
        WithTables(std::string(strategy) + "[risk]\nmax_open_orders=1\n",
                   "live"),
        NoEnv({{"KESTREL_KRAKEN_API_KEY", "key"},
               {"KESTREL_KRAKEN_API_SECRET", "c2VjcmV0"}}));
    ASSERT_OK(kraken_live);
    EXPECT_TRUE(CreateRunner("ma_crossover", *kraken_live).has_value());

    auto disabled = config::KrakenConfiguration::Parse(
        WithTables(std::string(strategy) + "[kraken]\nlive_trading=false\n"
                                           "[risk]\nmax_open_orders=1\n",
                   "live"),
        NoEnv({{"KESTREL_KRAKEN_API_KEY", "key"},
               {"KESTREL_KRAKEN_API_SECRET", "c2VjcmV0"}}));
    ASSERT_OK(disabled);
    EXPECT_EQ(RunnerFailure(*disabled).category,
              types::ErrorCategory::kNotImplemented);
}

// A provider connection made of fakes, so CreateRunner needs no network.
struct FakeComponents {
    std::shared_ptr<kestrel::testing::RecordingVenue> venue =
        std::make_shared<kestrel::testing::RecordingVenue>();
    int built = 0;

    ComponentsFactory Factory() {
        return [this](
                   const config::Configuration&) -> types::Result<Components> {
            ++built;
            // The runner takes ownership of its venue, so hand over a
            // forwarding wrapper and keep the real one for the test.
            return Components{std::make_shared<backtest::ReplayDataSource>(),
                              std::make_unique<Forward>(venue)};
        };
    }

   private:
    class Forward : public trading::TradingVenue {
       public:
        explicit Forward(std::shared_ptr<trading::TradingVenue> v)
            : mVenue(std::move(v)) {}
        std::string_view Name() const override { return mVenue->Name(); }
        types::Result<types::OrderAcknowledgement> PlaceOrder(
            const types::OrderRequest& r) override {
            return mVenue->PlaceOrder(r);
        }
        types::Result<types::OcoAcknowledgement> PlaceOco(
            const types::OcoRequest& r) override {
            return mVenue->PlaceOco(r);
        }
        types::Result<trading::CancelOutcome> CancelOrder(
            const std::string& id) override {
            return mVenue->CancelOrder(id);
        }
        types::Result<std::vector<std::string>> CancelAll() override {
            return mVenue->CancelAll();
        }
        types::Result<std::vector<types::OrderStatus>> GetOpenOrders()
            override {
            return mVenue->GetOpenOrders();
        }
        types::Result<types::OrderStatus> GetOrder(
            const std::string& id) override {
            return mVenue->GetOrder(id);
        }
        types::Result<types::OrderStatus> GetOrder(
            std::string_view sym, std::string_view id) override {
            return mVenue->GetOrder(sym, id);
        }
        types::Result<std::vector<types::Fill>> GetFills(
            types::Timestamp since) override {
            return mVenue->GetFills(since);
        }
        types::Result<std::vector<types::Position>> GetPositions() override {
            return mVenue->GetPositions();
        }
        types::Result<std::vector<types::Balance>> GetBalances() override {
            return mVenue->GetBalances();
        }
        std::string ClientOrderIdPrefix() const override {
            return mVenue->ClientOrderIdPrefix();
        }
        bool HasSharedAccountFills() const override {
            return mVenue->HasSharedAccountFills();
        }
        bool OwnsClientOrderId(std::string_view id) const override {
            return mVenue->OwnsClientOrderId(id);
        }
        bool ReportsPendingPlacements() const override {
            return mVenue->ReportsPendingPlacements();
        }
        std::optional<trading::PendingPlacement> LastPendingPlacement()
            const override {
            return mVenue->LastPendingPlacement();
        }
        types::Result<trading::PendingLookupResult> LookupPendingPlacement(
            const trading::PendingPlacement& pending) override {
            return mVenue->LookupPendingPlacement(pending);
        }
        void ClaimPendingOrder(const std::string& order_id,
                               const std::string& client_order_id = {},
                               const std::string& oco_id = {}) override {
            mVenue->ClaimPendingOrder(order_id, client_order_id, oco_id);
        }
        bool ClosingPosition(const types::Symbol& symbol) const override {
            return mVenue->ClosingPosition(symbol);
        }

       private:
        std::shared_ptr<trading::TradingVenue> mVenue;
    };
};

constexpr const char* kSmaParams =
    "[strategy]\nsymbol='BTC/USD'\nquantity='0.01'\n";

TEST(Factory, CreateRunnerBuildsARunnerWithAGateWhenLimitsApply) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kSmaParams) + "[risk]\nmax_daily_loss=100\n"),
        NoEnv());
    ASSERT_OK(cfg);
    FakeComponents fake;
    auto runner = CreateRunner("ma_crossover", *cfg, fake.Factory());
    ASSERT_OK(runner);
    EXPECT_EQ(fake.built, 1);
    ASSERT_NE((*runner)->RiskGate(), nullptr);
    EXPECT_FALSE((*runner)->RiskGate()->IsHalted());
}

TEST(Config, RecordingSectionIsParsed) {
    auto off = config::BinanceUSConfiguration::Parse(WithTables(""), NoEnv());
    ASSERT_OK(off);
    EXPECT_FALSE(off->GetRecording().enabled);
    EXPECT_EQ(off->GetRecording().pnl_interval, std::chrono::seconds(60));
    EXPECT_TRUE(off->GetRecording().latency);
    EXPECT_EQ(off->GetRecording().latency_interval, std::chrono::seconds(60));
    EXPECT_EQ(off->GetRecording().account_sync_interval, std::chrono::hours(1));

    auto on = config::BinanceUSConfiguration::Parse(
        WithTables("[recording]\nenabled=true\npnl_interval_ms=5000\n"),
        NoEnv());
    ASSERT_OK(on);
    EXPECT_TRUE(on->GetRecording().enabled);
    EXPECT_EQ(on->GetRecording().pnl_interval, std::chrono::seconds(5));

    auto latency = config::BinanceUSConfiguration::Parse(
        WithTables("[recording]\nlatency=false\nlatency_interval_ms=15000\n"),
        NoEnv());
    ASSERT_OK(latency);
    EXPECT_FALSE(latency->GetRecording().latency);
    EXPECT_EQ(latency->GetRecording().latency_interval,
              std::chrono::seconds(15));

    auto sync = config::BinanceUSConfiguration::Parse(
        WithTables("[recording]\naccount_sync_interval_ms=600000\n"), NoEnv());
    ASSERT_OK(sync);
    EXPECT_EQ(sync->GetRecording().account_sync_interval,
              std::chrono::minutes(10));
    auto never = config::BinanceUSConfiguration::Parse(
        WithTables("[recording]\naccount_sync_interval_ms=0\n"), NoEnv());
    ASSERT_OK(never);
    EXPECT_EQ(never->GetRecording().account_sync_interval,
              std::chrono::milliseconds::zero());

    for (const char* bad :
         {"[recording]\nenabled='yes'\n", "[recording]\npnl_interval_ms=-1\n",
          "[recording]\npnl_interval_ms=1.5\n", "[recording]\nenable=true\n",
          "[recording]\nlatency='yes'\n",
          "[recording]\nlatency_interval_ms=0\n",
          "[recording]\nlatency_interval_ms=2.5\n",
          "[recording]\naccount_sync_interval_ms=59999\n",
          "[recording]\naccount_sync_interval_ms=-1\n",
          "[recording]\naccount_sync_interval_ms='1h'\n"}) {
        EXPECT_FALSE(
            config::BinanceUSConfiguration::Parse(WithTables(bad), NoEnv())
                .has_value())
            << bad;
    }
}

TEST(Config, HttpSectionIsParsed) {
    auto off = config::BinanceUSConfiguration::Parse(WithTables(""), NoEnv());
    ASSERT_OK(off);
    EXPECT_EQ(off->GetHttp().slow_request, std::chrono::seconds(2));

    auto on = config::BinanceUSConfiguration::Parse(
        WithTables("[http]\nslow_request_ms=750\n"), NoEnv());
    ASSERT_OK(on);
    EXPECT_EQ(on->GetHttp().slow_request, std::chrono::milliseconds(750));

    for (const char* bad :
         {"[http]\nslow_request_ms=0\n", "[http]\nslow_request_ms='2s'\n",
          "[http]\nslow_request_ms=1.5\n", "[http]\nslow=1\n"}) {
        EXPECT_FALSE(
            config::BinanceUSConfiguration::Parse(WithTables(bad), NoEnv())
                .has_value())
            << bad;
    }
}

TEST(Factory, CreateRunnerRecordsThroughTheLogWhenEnabled) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kSmaParams) +
                   "[recording]\nenabled=true\npnl_interval_ms=0\n"),
        NoEnv());
    ASSERT_OK(cfg);
    FakeComponents fake;
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    std::string strategy_seen, venue_seen;
    auto runner =
        CreateRunner("ma_crossover", *cfg, fake.Factory(),
                     [&](const config::Configuration&,
                         const std::string& strategy, const std::string& venue)
                         -> types::Result<std::shared_ptr<trading::TradeLog>> {
                         strategy_seen = strategy;
                         venue_seen = venue;
                         return log;
                     });
    ASSERT_OK(runner);
    EXPECT_EQ(strategy_seen, "ma_crossover");
    // Paper: the provider (the data source's name), not the paper venue's.
    EXPECT_EQ(venue_seen, "replay");
}

TEST(Factory, CreateRunnerRecordsALiveRunUnderTheVenuesName) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kSmaParams) +
                       "[recording]\nenabled=true\npnl_interval_ms=0\n"
                       "[risk]\nmax_open_orders=5\n",
                   "live"),
        NoEnv({{"KESTREL_BINANCEUS_API_KEY", "k"},
               {"KESTREL_BINANCEUS_API_SECRET", "s"}}));
    ASSERT_OK(cfg);
    FakeComponents fake;
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    std::string venue_seen;
    auto runner =
        CreateRunner("ma_crossover", *cfg, fake.Factory(),
                     [&](const config::Configuration&, const std::string&,
                         const std::string& venue)
                         -> types::Result<std::shared_ptr<trading::TradeLog>> {
                         venue_seen = venue;
                         return log;
                     });
    ASSERT_OK(runner);
    EXPECT_EQ(venue_seen, "recording");
}

TEST(Factory, CreateRunnerDoesNotRecordUnlessEnabled) {
    auto cfg =
        config::BinanceUSConfiguration::Parse(WithTables(kSmaParams), NoEnv());
    ASSERT_OK(cfg);
    FakeComponents fake;
    bool asked = false;
    auto runner =
        CreateRunner("ma_crossover", *cfg, fake.Factory(),
                     [&](const config::Configuration&, const std::string&,
                         const std::string&)
                         -> types::Result<std::shared_ptr<trading::TradeLog>> {
                         asked = true;
                         return std::shared_ptr<trading::TradeLog>();
                     });
    ASSERT_OK(runner);
    EXPECT_FALSE(asked);
}

TEST(Factory, CreateRunnerFailsWhenRecordingCannotBeSetUp) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kSmaParams) + "[recording]\nenabled=true\n"),
        NoEnv());
    ASSERT_OK(cfg);
    FakeComponents fake;
    auto failing = CreateRunner(
        "ma_crossover", *cfg, fake.Factory(),
        [](const config::Configuration&, const std::string&, const std::string&)
            -> types::Result<std::shared_ptr<trading::TradeLog>> {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        });
    ASSERT_FALSE(failing.has_value());
    EXPECT_NE(failing.error().message.find("recording"), std::string::npos);

    // The default log needs a [database], which this configuration lacks.
    auto no_database = CreateRunner("ma_crossover", *cfg, fake.Factory());
    ASSERT_FALSE(no_database.has_value());
    EXPECT_EQ(no_database.error().category, types::ErrorCategory::kNotFound);
}

// A market maker with a loss cap keeps state; `make_state` stands in for
// the database.
constexpr const char* kCappedMaker =
    "[strategy]\nsymbol='BTC/USD'\nquantity='0.01'\nhalf_spread_bps=4\n"
    "max_inventory='0.1'\nloss_cap=true\nloss_cap_amount='5'\n";

types::Result<std::unique_ptr<strategy::Runner>> MakerRunner(
    const config::Configuration& cfg, FakeComponents& fake,
    types::Result<std::shared_ptr<strategy::StateStore>> store,
    std::string* venue_seen = nullptr) {
    return CreateRunner(
        "market_maker", cfg, fake.Factory(),
        [](const config::Configuration&, const std::string&, const std::string&)
            -> types::Result<std::shared_ptr<trading::TradeLog>> {
            return types::MakeError(types::ErrorCategory::kInternal,
                                    "not asked");
        },
        [store, venue_seen](const config::Configuration&,
                            const std::string& venue) {
            if (venue_seen) {
                *venue_seen = venue;
            }
            return store;
        });
}

TEST(Factory, CreateRunnerGivesAStrategyThatKeepsStateAStore) {
    auto cfg = config::BinanceUSConfiguration::Parse(WithTables(kCappedMaker),
                                                     NoEnv());
    ASSERT_OK(cfg);
    FakeComponents fake;
    std::string venue;
    auto runner = MakerRunner(*cfg, fake,
                              std::shared_ptr<strategy::StateStore>(), &venue);
    ASSERT_OK(runner);
    EXPECT_EQ(venue, "replay");  // the provider: the data source's name
}

TEST(Factory, WithoutADatabaseAPaperRunKeepsNoStateButALiveOneIsRefused) {
    const auto none =
        types::MakeError(types::ErrorCategory::kNotFound, "no [database]");
    auto paper = config::BinanceUSConfiguration::Parse(WithTables(kCappedMaker),
                                                       NoEnv());
    ASSERT_OK(paper);
    FakeComponents fake;
    EXPECT_TRUE(
        MakerRunner(*paper, fake, std::unexpected(none.error())).has_value());
    // A database that is configured but fails is an error in paper too.
    auto down = MakerRunner(
        *paper, fake,
        types::MakeError(types::ErrorCategory::kNetwork, "refused"));
    ASSERT_FALSE(down);
    EXPECT_NE(down.error().message.find("strategy state"), std::string::npos);

    auto live = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kCappedMaker) + "[risk]\nmax_open_orders=5\n",
                   "live"),
        NoEnv({{"KESTREL_BINANCEUS_API_KEY", "k"},
               {"KESTREL_BINANCEUS_API_SECRET", "s"}}));
    ASSERT_OK(live);
    FakeComponents live_fake;
    auto refused = MakerRunner(*live, live_fake, std::unexpected(none.error()));
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().message.find("strategy state"),
              std::string::npos);
}

TEST(Factory, CreateRunnerAppliesThePerStrategyLimits) {
    // Only the override sets a limit, so only ma_crossover gets a gate.
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kSmaParams) +
                   "[risk.ma_crossover]\nmax_open_orders=1\n"),
        NoEnv());
    ASSERT_OK(cfg);
    FakeComponents fake;
    auto runner = CreateRunner("ma_crossover", *cfg, fake.Factory());
    ASSERT_OK(runner);
    EXPECT_NE((*runner)->RiskGate(), nullptr);
}

TEST(Factory, CreateRunnerWithoutLimitsHasNoGateInPaperMode) {
    auto cfg =
        config::BinanceUSConfiguration::Parse(WithTables(kSmaParams), NoEnv());
    ASSERT_OK(cfg);
    FakeComponents fake;
    auto runner = CreateRunner("ma_crossover", *cfg, fake.Factory());
    ASSERT_OK(runner);
    EXPECT_EQ((*runner)->RiskGate(), nullptr);
}

TEST(Factory, CreateRunnerFailsIfTheDailyLossCountCannotStart) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kSmaParams) + "[risk]\nmax_daily_loss=100\n"),
        NoEnv());
    ASSERT_OK(cfg);
    FakeComponents fake;
    fake.venue->fail_reads = true;  // GetPositions fails
    auto runner = CreateRunner("ma_crossover", *cfg, fake.Factory());
    ASSERT_FALSE(runner.has_value());
    EXPECT_NE(runner.error().message.find("cannot start the daily loss count"),
              std::string::npos)
        << runner.error().message;
}

TEST(Factory, CreateRunnerReportsAFailedConnection) {
    auto cfg =
        config::BinanceUSConfiguration::Parse(WithTables(kSmaParams), NoEnv());
    ASSERT_OK(cfg);
    auto runner = CreateRunner(
        "ma_crossover", *cfg,
        [](const config::Configuration&) -> types::Result<Components> {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        });
    ASSERT_FALSE(runner.has_value());
    EXPECT_EQ(runner.error().category, types::ErrorCategory::kNetwork);
    EXPECT_NE(runner.error().message.find("startup: "), std::string::npos);
}

TEST(Factory, CreateRunnerChecksBeforeConnecting) {
    auto cfg =
        config::BinanceUSConfiguration::Parse(WithTables(kSmaParams), NoEnv());
    ASSERT_OK(cfg);
    FakeComponents fake;
    EXPECT_FALSE(CreateRunner("nope", *cfg, fake.Factory()).has_value());
    EXPECT_EQ(fake.built, 0);  // refused before any connection was made
}

TEST(Factory, CreateRunnerScopesStartingAccountFillsToLiveSpotRuns) {
    const auto binance_env = NoEnv({{"KESTREL_BINANCEUS_API_KEY", "k"},
                                    {"KESTREL_BINANCEUS_API_SECRET", "s"}});
    using Clock = strategy::RunnerOptions::Clock;
    using StartingFills = strategy::RunnerOptions::StartingFills;
    using FillsResult =
        types::Result<strategy::RunnerOptions::StartingFillsLoader>;
    const auto no_log = [](const config::Configuration&, const std::string&,
                           const std::string&) {
        return types::Result<std::shared_ptr<trading::TradeLog>>(
            types::MakeError(types::ErrorCategory::kInternal, "not asked"));
    };
    const auto no_state = [](const config::Configuration&, const std::string&) {
        return types::Result<std::shared_ptr<strategy::StateStore>>(
            types::MakeError(types::ErrorCategory::kInternal, "not asked"));
    };

    // Paper mode never asks for account_fills.
    auto paper = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kSmaParams) + "[risk]\nmax_open_orders=1\n"),
        NoEnv());
    ASSERT_OK(paper);
    FakeComponents paper_fake;
    bool paper_asked = false;
    ASSERT_OK(CreateRunner(
        "ma_crossover", *paper, paper_fake.Factory(), no_log, no_state,
        [&](const config::Configuration&, const std::string&) {
            paper_asked = true;
            return FillsResult{};
        }));
    EXPECT_FALSE(paper_asked);

    // Schwab live mode reports brokerage positions natively, so it never asks
    // for account_fills either.
    auto schwab = config::SchwabConfiguration::Parse(
        "[general]\nprovider='schwab'\nmode='live'\nsymbols=['BTC/USD']\n" +
            std::string(kSmaParams) +
            "[schwab]\nlive_trading=true\n[risk]\nmax_open_orders=1\n",
        NoEnv());
    ASSERT_OK(schwab);
    FakeComponents schwab_fake;
    bool schwab_asked = false;
    ASSERT_OK(CreateRunner(
        "ma_crossover", *schwab, schwab_fake.Factory(), no_log, no_state,
        [&](const config::Configuration&, const std::string&) {
            schwab_asked = true;
            return FillsResult{};
        }));
    EXPECT_FALSE(schwab_asked);

    // Live spot mode without recording and without a [database] never asks
    // either: there is no history to read.
    auto unrecorded = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kSmaParams) + "[risk]\nmax_open_orders=1\n",
                   "live"),
        binance_env);
    ASSERT_OK(unrecorded);
    FakeComponents unrecorded_fake;
    bool unrecorded_asked = false;
    ASSERT_OK(CreateRunner(
        "ma_crossover", *unrecorded, unrecorded_fake.Factory(), no_log,
        no_state, [&](const config::Configuration&, const std::string&) {
            unrecorded_asked = true;
            return FillsResult{};
        }));
    EXPECT_FALSE(unrecorded_asked);

    const auto fake_state = [](const config::Configuration&,
                               const std::string&) {
        return types::Result<std::shared_ptr<strategy::StateStore>>(
            std::shared_ptr<strategy::StateStore>{});
    };
    constexpr const char* kStatelessMaker =
        "[strategy]\nsymbol='BTC/USD'\nquantity='0.01'\nhalf_spread_bps=4\n"
        "max_inventory='0.1'\n";

    // Unrecorded with a [database], a strategy that cannot adopt (MayAdopt is
    // false: ma_crossover, adopt_holdings=false, stateless market_maker, or
    // market_maker with reset_state=true) never connects or syncs either.
    for (const auto& [name, params] :
         std::vector<std::pair<std::string, std::string>>{
             {"ma_crossover", std::string(kSmaParams)},
             {"trend_ensemble", "[strategy]\nadopt_holdings=false\n"},
             {"market_maker", std::string(kStatelessMaker)},
             {"market_maker", std::string(kCappedMaker) + "reset_state=true\n"},
         }) {
        SCOPED_TRACE(name);
        auto non_adopting = config::BinanceUSConfiguration::Parse(
            WithTables(
                params + "[risk]\nmax_open_orders=2\n[database]\nhost='db'\n",
                "live"),
            binance_env);
        ASSERT_OK(non_adopting);
        FakeComponents fake;
        bool asked = false;
        ASSERT_OK(CreateRunner(
            name, *non_adopting, fake.Factory(), no_log, fake_state,
            [&](const config::Configuration&, const std::string&) {
                asked = true;
                return FillsResult{};
            }));
        EXPECT_FALSE(asked);
    }

    // Unrecorded with a [database] and a strategy that may adopt
    // (adopt_holdings=true, or stateful market_maker without reset_state), it
    // asks: the risk gate takes what the strategy adopts at its start at the
    // history's cost. An unreachable database only warns: the gate falls back
    // to the startup price.
    for (const auto& [name, params] :
         std::vector<std::pair<std::string, std::string>>{
             {"trend_ensemble", "[strategy]\nadopt_holdings=true\n"},
             {"momentum_rotation",
              "[strategy]\ntop_n=1\nadopt_holdings=true\n"},
             {"market_maker", std::string(kCappedMaker)},
         }) {
        SCOPED_TRACE(name);
        auto gate_only = config::BinanceUSConfiguration::Parse(
            WithTables(params + "[risk]\nmax_open_orders=2\n"
                                "[database]\nhost='db.local'\n",
                       "live"),
            binance_env);
        ASSERT_OK(gate_only);
        FakeComponents gate_only_fake;
        bool gate_only_asked = false;
        ASSERT_OK(CreateRunner(
            name, *gate_only, gate_only_fake.Factory(), no_log, fake_state,
            [&](const config::Configuration&, const std::string&) {
                gate_only_asked = true;
                return FillsResult(types::MakeError(
                    types::ErrorCategory::kNetwork, "db down"));
            }));
        EXPECT_TRUE(gate_only_asked);
    }

    // Live spot mode with recording passes venue->Name() ("recording" on
    // FakeComponents), gracefully handles a missing [database] (default
    // OpenAccountFills -> kNotFound), and fails closed if a configured
    // database fails.
    auto live = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kSmaParams) + "[risk]\nmax_open_orders=1\n" +
                       "[recording]\nenabled=true\n",
                   "live"),
        binance_env);
    ASSERT_OK(live);
    const auto fake_log = [](const config::Configuration&, const std::string&,
                             const std::string&) {
        return types::Result<std::shared_ptr<trading::TradeLog>>(
            std::make_shared<kestrel::testing::FakeTradeLog>());
    };
    FakeComponents live_fake;
    std::string venue_seen;
    ASSERT_OK(CreateRunner(
        "ma_crossover", *live, live_fake.Factory(), fake_log, no_state,
        [&](const config::Configuration&, const std::string& venue) {
            venue_seen = venue;
            return FillsResult{[](trading::TradingVenue&, const Clock& clock) {
                return types::Result<StartingFills>(StartingFills{clock(), {}});
            }};
        }));
    EXPECT_EQ(venue_seen, "recording");

    // Default OpenAccountFills with no [database] configured succeeds cleanly.
    FakeComponents no_db_fake;
    ASSERT_OK(CreateRunner("ma_crossover", *live, no_db_fake.Factory(),
                           fake_log, no_state));

    // A database error other than kNotFound fails CreateRunner.
    FakeComponents broken_db_fake;
    auto failed = CreateRunner(
        "ma_crossover", *live, broken_db_fake.Factory(), fake_log, no_state,
        [](const config::Configuration&, const std::string&) {
            return FillsResult(
                types::MakeError(types::ErrorCategory::kNetwork, "db down"));
        });
    ASSERT_FALSE(failed.has_value());
    EXPECT_NE(failed.error().message.find("account fills"), std::string::npos);
}

// A recorded live run on a venue whose fills are account-wide gets an
// account_fills sync bound to its own venue instance; paper and unrecorded
// runs, other venues and a zero interval get none.
TEST(Factory, CreateRunnerSyncsAccountFillsOnRecordedLiveRuns) {
    const auto binance_env = NoEnv({{"KESTREL_BINANCEUS_API_KEY", "k"},
                                    {"KESTREL_BINANCEUS_API_SECRET", "s"}});
    using SyncResult = types::Result<strategy::RunnerOptions::AccountSync>;
    const auto fake_log = [](const config::Configuration&, const std::string&,
                             const std::string&) {
        return types::Result<std::shared_ptr<trading::TradeLog>>(
            std::make_shared<kestrel::testing::FakeTradeLog>());
    };
    const auto no_state = [](const config::Configuration&, const std::string&) {
        return types::Result<std::shared_ptr<strategy::StateStore>>(
            types::MakeError(types::ErrorCategory::kInternal, "not asked"));
    };
    const auto no_fills = [](const config::Configuration&, const std::string&) {
        return types::Result<strategy::RunnerOptions::StartingFillsLoader>(
            types::MakeError(types::ErrorCategory::kNotFound, "no database"));
    };
    struct Asked {
        int times = 0;
        std::shared_ptr<trading::TradingVenue> venue;
    };
    const auto sync_for = [](Asked& asked) {
        return [&asked](const config::Configuration&,
                        const std::shared_ptr<trading::TradingVenue>& venue) {
            ++asked.times;
            asked.venue = venue;
            return SyncResult(strategy::RunnerOptions::AccountSync([] {
                return types::Result<types::FillSync>(types::FillSync{});
            }));
        };
    };
    const auto parse = [&](const std::string& extra, const char* mode) {
        return config::BinanceUSConfiguration::Parse(
            WithTables(
                std::string(kSmaParams) + "[risk]\nmax_open_orders=1\n" + extra,
                mode),
            std::string(mode) == "live" ? binance_env : NoEnv());
    };
    const std::string recorded = "[recording]\nenabled=true\n";

    // Recorded, live, account-wide fills: asked once, with the run's venue.
    auto live = parse(recorded, "live");
    ASSERT_OK(live);
    FakeComponents shared;
    shared.venue->shared_account_fills = true;
    Asked asked;
    ASSERT_OK(CreateRunner("ma_crossover", *live, shared.Factory(), fake_log,
                           no_state, no_fills, sync_for(asked)));
    EXPECT_EQ(asked.times, 1);
    ASSERT_NE(asked.venue, nullptr);
    EXPECT_EQ(asked.venue->Name(), "recording");
    const int calls_before = shared.venue->get_fills_calls;
    ASSERT_OK(asked.venue->GetFills(types::Timestamp{}));
    EXPECT_EQ(shared.venue->get_fills_calls, calls_before + 1);

    // A venue whose fills are only its own, a zero interval, paper mode and
    // an unrecorded run are never asked.
    for (const auto& [extra, mode, account_wide] :
         std::vector<std::tuple<std::string, const char*, bool>>{
             {recorded, "live", false},
             {recorded + "account_sync_interval_ms=0\n", "live", true},
             {recorded, "paper", true},
             {"", "live", true}}) {
        auto cfg = parse(extra, mode);
        ASSERT_OK(cfg);
        FakeComponents fake;
        fake.venue->shared_account_fills = account_wide;
        Asked never;
        ASSERT_OK(CreateRunner("ma_crossover", *cfg, fake.Factory(), fake_log,
                               no_state, no_fills, sync_for(never)));
        EXPECT_EQ(never.times, 0) << extra << mode;
    }

    // No [database] (kNotFound) runs without the sync; any other failure to
    // set it up is fatal, as recording is.
    FakeComponents no_db;
    no_db.venue->shared_account_fills = true;
    ASSERT_OK(CreateRunner("ma_crossover", *live, no_db.Factory(), fake_log,
                           no_state, no_fills,
                           [](const config::Configuration&,
                              const std::shared_ptr<trading::TradingVenue>&) {
                               return SyncResult(types::MakeError(
                                   types::ErrorCategory::kNotFound, "none"));
                           }));
    FakeComponents broken;
    broken.venue->shared_account_fills = true;
    auto failed = CreateRunner(
        "ma_crossover", *live, broken.Factory(), fake_log, no_state, no_fills,
        [](const config::Configuration&,
           const std::shared_ptr<trading::TradingVenue>&) {
            return SyncResult(
                types::MakeError(types::ErrorCategory::kNetwork, "db down"));
        });
    ASSERT_FALSE(failed.has_value());
    EXPECT_NE(failed.error().message.find("account sync"), std::string::npos);
}

TEST(Factory, ValidateForRunRefusesUnsafeLiveModes) {
    auto paper = config::BinanceUSConfiguration::Parse(WithTables(""), NoEnv());
    ASSERT_OK(paper);
    EXPECT_TRUE(ValidateForRun(*paper, paper->GetRiskLimits()).has_value());

    const auto env = NoEnv({{"KESTREL_BINANCEUS_API_KEY", "k"},
                            {"KESTREL_BINANCEUS_API_SECRET", "s"}});
    auto no_risk =
        config::BinanceUSConfiguration::Parse(WithTables("", "live"), env);
    ASSERT_OK(no_risk);
    auto refused = ValidateForRun(*no_risk, no_risk->GetRiskLimits());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().category, types::ErrorCategory::kInvalidArgument);

    auto live = config::BinanceUSConfiguration::Parse(
        WithTables("[risk]\nmax_open_orders=1\n", "live"), env);
    ASSERT_OK(live);
    EXPECT_TRUE(ValidateForRun(*live, live->GetRiskLimits()).has_value());

    // Schwab's venue is on by default; [schwab] live_trading = false turns it
    // off.
    const std::string schwab_base =
        "[general]\nprovider='schwab'\nmode='live'\nsymbols=['SPY']\n"
        "[risk]\nmax_open_orders=1\n";
    auto schwab_default =
        config::SchwabConfiguration::Parse(schwab_base, NoEnv());
    ASSERT_OK(schwab_default);
    EXPECT_TRUE(ValidateForRun(*schwab_default, schwab_default->GetRiskLimits())
                    .has_value());
    auto schwab_off = config::SchwabConfiguration::Parse(
        schwab_base + "[schwab]\nlive_trading=false\n", NoEnv());
    ASSERT_OK(schwab_off);
    auto schwab_refused =
        ValidateForRun(*schwab_off, schwab_off->GetRiskLimits());
    ASSERT_FALSE(schwab_refused);
    EXPECT_NE(schwab_refused.error().message.find("live_trading"),
              std::string::npos);

    // Kraken's venue is on by default; [kraken] live_trading = false turns it
    // off.
    const auto kraken_env = NoEnv({{"KESTREL_KRAKEN_API_KEY", "key"},
                                   {"KESTREL_KRAKEN_API_SECRET", "c2VjcmV0"}});
    const std::string kraken_base =
        "[general]\nprovider='kraken'\nmode='live'\nsymbols=['BTC/USD']\n"
        "[risk]\nmax_open_orders=1\n";
    auto kraken_default =
        config::KrakenConfiguration::Parse(kraken_base, kraken_env);
    ASSERT_OK(kraken_default);
    EXPECT_TRUE(kraken_default->LiveTrading());
    EXPECT_TRUE(ValidateForRun(*kraken_default, kraken_default->GetRiskLimits())
                    .has_value());

    auto kraken_on = config::KrakenConfiguration::Parse(
        kraken_base + "[kraken]\nlive_trading=true\n", kraken_env);
    ASSERT_OK(kraken_on);
    EXPECT_TRUE(kraken_on->LiveTrading());
    EXPECT_TRUE(
        ValidateForRun(*kraken_on, kraken_on->GetRiskLimits()).has_value());

    auto kraken_off = config::KrakenConfiguration::Parse(
        kraken_base + "[kraken]\nlive_trading=false\n", kraken_env);
    ASSERT_OK(kraken_off);
    EXPECT_FALSE(kraken_off->LiveTrading());
    auto kraken_refused =
        ValidateForRun(*kraken_off, kraken_off->GetRiskLimits());
    ASSERT_FALSE(kraken_refused.has_value());
    EXPECT_EQ(kraken_refused.error().category,
              types::ErrorCategory::kNotImplemented);
    EXPECT_EQ(kraken_refused.error().message,
              "live trading on kraken is disabled ([kraken] live_trading = "
              "false)");
    EXPECT_FALSE(config::KrakenConfiguration::Parse(
                     kraken_base + "[kraken]\nlive_trading='yes'\n", kraken_env)
                     .has_value());
}

TEST(SchwabTokenStore, SaveLoadRoundTripAndPermissions) {
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-token-test";
    std::filesystem::create_directories(dir);
    config::SchwabTokenStore store(dir / "tokens.json");
    EXPECT_EQ(store.Load().error().category, types::ErrorCategory::kNotFound);

    config::SchwabTokens t{"access", "refresh",
                           types::FromEpochSeconds(1'700'000'000),
                           types::FromEpochSeconds(1'700'000'000 + 7 * 86400)};
    ASSERT_OK(store.Save(t));
    auto loaded = store.Load();
    ASSERT_OK(loaded);
    EXPECT_EQ(loaded->refresh_token, "refresh");
    EXPECT_EQ(loaded->refresh_expires_at, t.refresh_expires_at);
    EXPECT_EQ(std::filesystem::status(dir / "tokens.json").permissions() &
                  (std::filesystem::perms::group_all |
                   std::filesystem::perms::others_all),
              std::filesystem::perms::none);
    std::filesystem::remove_all(dir);
}

// Each save writes its own temporary file and renames it over the token
// file, so concurrent saves (`authorize` while `run` renews) leave one whole
// file, and nothing behind.
TEST(SchwabTokenStore, ConcurrentSavesLeaveOneWholeFile) {
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-token-race-test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const config::SchwabTokenStore store(dir / "tokens.json");
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&store, i] {
            for (int k = 0; k < 50; ++k) {
                const std::string token(
                    static_cast<std::size_t>(100 + (i * 50 + k) % 300), 'a');
                EXPECT_TRUE(store
                                .Save({token, "refresh-" + std::to_string(i),
                                       types::FromEpochSeconds(1'700'000'000),
                                       types::FromEpochSeconds(1'700'600'000)})
                                .has_value());
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    auto loaded = store.Load();
    ASSERT_OK(loaded);
    EXPECT_EQ(loaded->refresh_token.rfind("refresh-", 0), 0u);
    int files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        (void)entry;
        ++files;
    }
    EXPECT_EQ(files, 1);  // no temporary file left behind
    std::filesystem::remove_all(dir);
}

TEST(SchwabTokenStore, SaveUnlessSupersededKeepsALaterAuthorization) {
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-token-supersede-test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const config::SchwabTokenStore store(dir / "tokens.json");
    const config::SchwabTokens old{"a1", "r1", types::FromEpochSeconds(100),
                                   types::FromEpochSeconds(1000)};

    // No file yet: saved.
    auto first = store.SaveUnlessSuperseded(old);
    ASSERT_OK(first);
    EXPECT_FALSE(first->has_value());

    // The same deadline (a renewal): saved over it.
    auto renewed = old;
    renewed.access_token = "a2";
    auto second = store.SaveUnlessSuperseded(renewed);
    ASSERT_OK(second);
    EXPECT_FALSE(second->has_value());
    EXPECT_EQ(store.Load()->access_token, "a2");

    // A later authorization in the file: left alone and returned.
    const config::SchwabTokens later{"b1", "r2", types::FromEpochSeconds(500),
                                     types::FromEpochSeconds(5000)};
    ASSERT_OK(store.Save(later));
    auto third = store.SaveUnlessSuperseded(renewed);
    ASSERT_OK(third);
    ASSERT_TRUE(third->has_value());
    EXPECT_EQ((*third)->refresh_token, "r2");
    EXPECT_EQ(store.Load()->refresh_token, "r2");

    // A corrupt file is replaced.
    std::ofstream(dir / "tokens.json") << "not json";
    auto fourth = store.SaveUnlessSuperseded(renewed);
    ASSERT_OK(fourth);
    EXPECT_FALSE(fourth->has_value());
    EXPECT_EQ(store.Load()->access_token, "a2");
    std::filesystem::remove_all(dir);
}

TEST(SchwabTokenStore, ConcurrentRenewalsNeverOverwriteAReauthorization) {
    const auto dir = std::filesystem::temp_directory_path() /
                     "kestrel-token-supersede-race-test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const config::SchwabTokenStore store(dir / "tokens.json");
    const auto old_deadline = types::FromEpochSeconds(1'700'600'000);
    const auto new_deadline = types::FromEpochSeconds(1'701'200'000);
    ASSERT_OK(store.Save(
        {"a0", "r-old", types::FromEpochSeconds(1'700'000'000), old_deadline}));

    std::atomic<bool> reauthorized{false};
    std::vector<std::thread> threads;
    for (int i = 0; i < 6; ++i) {
        threads.emplace_back([&, i] {
            for (int k = 0; k < 40; ++k) {
                auto r = store.SaveUnlessSuperseded(
                    {"renew-" + std::to_string(i * 40 + k), "r-old",
                     types::FromEpochSeconds(1'700'001'800), old_deadline});
                EXPECT_TRUE(r.has_value());
                if (reauthorized.load()) {
                    // Once `authorize` has completed, every renewal sees it.
                    auto loaded = store.Load();
                    EXPECT_TRUE(loaded.has_value());
                    if (loaded) {
                        EXPECT_EQ(loaded->refresh_expires_at, new_deadline);
                    }
                }
            }
        });
    }
    threads.emplace_back([&] {
        for (int k = 0; k < 10; ++k) {
            EXPECT_TRUE(store
                            .Save({"auth-" + std::to_string(k), "r-new",
                                   types::FromEpochSeconds(1'700'601'800),
                                   new_deadline})
                            .has_value());
            reauthorized.store(true);
        }
    });
    for (auto& t : threads) {
        t.join();
    }
    auto final_tokens = store.Load();
    ASSERT_OK(final_tokens);
    EXPECT_EQ(final_tokens->refresh_token, "r-new");
    EXPECT_EQ(final_tokens->refresh_expires_at, new_deadline);
    std::filesystem::remove_all(dir);
}

TEST(SchwabTokenStore, AFailedSaveLeavesNoTemporaryFile) {
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-token-fail-test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir / "tokens.json");  // a directory
    const config::SchwabTokenStore store(dir / "tokens.json");
    EXPECT_FALSE(store.Save(
        {"a", "r", types::FromEpochSeconds(1), types::FromEpochSeconds(2)}));
    int files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        (void)entry;
        ++files;
    }
    EXPECT_EQ(files, 1);  // only the directory in the way
    std::filesystem::remove_all(dir);
}

TEST(SchwabTokenStore, HealthClassification) {
    using config::SchwabTokenHealth;
    const auto issued = types::FromEpochSeconds(1'700'000'000);
    config::SchwabTokens t{"a", "r", issued + std::chrono::minutes(30),
                           issued + std::chrono::hours(24 * 7)};
    EXPECT_EQ(config::SchwabTokenStore::Check(t, issued),
              SchwabTokenHealth::kValid);
    EXPECT_EQ(
        config::SchwabTokenStore::Check(t, issued + std::chrono::hours(1)),
        SchwabTokenHealth::kAccessExpired);
    EXPECT_EQ(config::SchwabTokenStore::Check(
                  t, issued + std::chrono::hours(24 * 7 - 2)),
              SchwabTokenHealth::kAccessExpired);  // warns, still refreshable
    EXPECT_EQ(
        config::SchwabTokenStore::Check(t, issued + std::chrono::hours(24 * 7)),
        SchwabTokenHealth::kReauthorizationRequired);
}

TEST(Factory, AcquireLiveRunLockBlocksConcurrentSameAccountAndSymbolOnly) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("kestrel-run-lock-test-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);

    const std::string btc_tables =
        "[strategy]\nsymbol='BTC/USD'\nquantity='0.01'\n"
        "[risk]\nmax_open_orders=2\n";
    const std::string eth_tables =
        "[strategy]\nsymbol='ETH/USD'\nquantity='0.01'\n"
        "[risk]\nmax_open_orders=2\n";

    // Paper mode acquires no file locks and allows concurrent runs.
    auto paper =
        config::BinanceUSConfiguration::Parse(WithTables(btc_tables), NoEnv());
    ASSERT_OK(paper);
    auto paper_lock1 = AcquireLiveRunLock("ma_crossover", *paper, dir);
    auto paper_lock2 = AcquireLiveRunLock("ma_crossover", *paper, dir);
    ASSERT_OK(paper_lock1);
    ASSERT_OK(paper_lock2);
    EXPECT_TRUE(paper_lock1->Empty());

    // Live mode locks (provider, account, symbol).
    const auto acct1_env = NoEnv({{"KESTREL_BINANCEUS_API_KEY", "secret-key-1"},
                                  {"KESTREL_BINANCEUS_API_SECRET", "s1"}});
    const auto acct2_env = NoEnv({{"KESTREL_BINANCEUS_API_KEY", "secret-key-2"},
                                  {"KESTREL_BINANCEUS_API_SECRET", "s2"}});
    auto live_btc_1 = config::BinanceUSConfiguration::Parse(
        WithTables(btc_tables, "live"), acct1_env);
    auto live_eth_1 = config::BinanceUSConfiguration::Parse(
        WithTables(eth_tables, "live"), acct1_env);
    auto live_btc_2 = config::BinanceUSConfiguration::Parse(
        WithTables(btc_tables, "live"), acct2_env);
    ASSERT_OK(live_btc_1);
    ASSERT_OK(live_eth_1);
    ASSERT_OK(live_btc_2);

    {
        auto first = AcquireLiveRunLock("ma_crossover", *live_btc_1, dir);
        ASSERT_OK(first);
        EXPECT_FALSE(first->Empty());

        // Second live run on same (provider, account, BTC/USD) is rejected!
        auto dup = AcquireLiveRunLock("breakout", *live_btc_1, dir);
        ASSERT_FALSE(dup);
        EXPECT_EQ(dup.error().category, types::ErrorCategory::kRejected);
        EXPECT_NE(
            dup.error().message.find("another live run is already active"),
            std::string::npos);
        EXPECT_NE(dup.error().message.find("BTC/USD"), std::string::npos);
        EXPECT_NE(dup.error().message.find("strategy=ma_crossover"),
                  std::string::npos);
        // Raw API key never leaks into error messages or lock filenames.
        EXPECT_EQ(dup.error().message.find("secret-key-1"), std::string::npos);
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            EXPECT_EQ(entry.path().filename().string().find("secret-key-1"),
                      std::string::npos);
        }

        // Second live run on the SAME account trading BTC/USDT (different pair,
        // same BTC base asset) is ALSO rejected on this host so CheckHoldings
        // never fights over shared account-wide BTC balances.
        auto live_btc_usdt_1 = config::BinanceUSConfiguration::Parse(
            "[general]\nprovider='binanceus'\nmode='live'\n"
            "symbols=['BTC/USDT']\n"
            "[strategy]\nsymbol='BTC/USDT'\nquantity='0.01'\n"
            "[risk]\nmax_open_orders=2\n",
            acct1_env);
        ASSERT_OK(live_btc_usdt_1);
        auto shared_base =
            AcquireLiveRunLock("ma_crossover", *live_btc_usdt_1, dir);
        ASSERT_FALSE(shared_base);
        EXPECT_EQ(shared_base.error().category,
                  types::ErrorCategory::kRejected);
        EXPECT_NE(shared_base.error().message.find("base asset BTC"),
                  std::string::npos);
        EXPECT_NE(shared_base.error().message.find("BTC/USDT"),
                  std::string::npos);

        // Different base asset on the same account succeeds.
        auto other_sym = AcquireLiveRunLock("ma_crossover", *live_eth_1, dir);
        ASSERT_OK(other_sym);

        // Different account on the same symbol succeeds.
        auto other_acct = AcquireLiveRunLock("ma_crossover", *live_btc_2, dir);
        ASSERT_OK(other_acct);
    }

    // Once `first` goes out of scope, a new live run on BTC/USD succeeds, and
    // CreateRunner's pre-built strategy overload builds once without re-running
    // CreateStrategy.
    auto limits = ResolveRiskLimits("ma_crossover", *live_btc_1);
    ASSERT_OK(limits);
    ASSERT_OK(ValidateForRun(*live_btc_1, *limits));
    auto strategy = CreateStrategy("ma_crossover", *live_btc_1);
    ASSERT_OK(strategy);
    auto after_release = AcquireLiveRunLock("ma_crossover", *live_btc_1,
                                            (*strategy)->Needs().symbols, dir);
    ASSERT_OK(after_release);
    FakeComponents fake;
    auto prebuilt_runner =
        CreateRunner("ma_crossover", *live_btc_1, std::move(*strategy), *limits,
                     fake.Factory());
    ASSERT_OK(prebuilt_runner);
    EXPECT_EQ(fake.built, 1);

    std::filesystem::remove_all(dir);
}

TEST(Factory, CreateRunnerWiresTradeLogRunIdIntoBinanceUSAndKrakenClientTags) {
    const auto env = NoEnv(
        {{"KESTREL_BINANCEUS_API_KEY", "k"},
         {"KESTREL_BINANCEUS_API_SECRET", "s"},
         {"KESTREL_KRAKEN_API_KEY", "k"},
         {"KESTREL_KRAKEN_API_SECRET",
          "kQH5HW/8p1uGOVjbgWA7FunAmGO8lsSUXNsu3eow76sz84Q18fWxnyRzBHCd3pd5nE9q"
          "a99HAZtuZuj6F1huXg=="}});

    auto ds = std::make_shared<backtest::ReplayDataSource>();
    ds->SetSymbolInfo({"BTC/USD", D("0.01"), D("0.001"), D("0.001"), D("1")});

    // 1. Binance.US with [recording] enabled sets kst-<run_id>-<tag4>-1.
    auto binance_cfg = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kSmaParams) + "[risk]\nmax_open_orders=5\n"
                                             "[recording]\nenabled=true\n",
                   "live"),
        env);
    ASSERT_OK(binance_cfg);
    auto binance_http = std::make_shared<kestrel::testing::RoutedHttp>();
    binance_http->Push("/api/v3/time", "{\"serverTime\":1700000000000}");

    trading::BinanceUSTradingVenue* raw_binance = nullptr;
    auto log = std::make_shared<kestrel::testing::FakeTradeLog>();
    log->run_id = 77;
    auto runner = CreateRunner(
        "ma_crossover", *binance_cfg,
        [&](const config::Configuration&) -> types::Result<Components> {
            trading::BinanceUSApi::Options opts;
            opts.weight_per_second = 100'000;
            opts.weight_burst = 100'000;
            opts.orders_per_second = 100'000;
            opts.order_burst = 100'000;
            auto v = std::make_unique<trading::BinanceUSTradingVenue>(
                config::BinanceUSCredentials{"k", "s"}, ds,
                std::vector<types::Symbol>{"BTC/USD"}, binance_http, opts);
            raw_binance = v.get();
            return Components{ds, std::move(v)};
        },
        [&](const config::Configuration&, const std::string&,
            const std::string&) {
            return types::Result<std::shared_ptr<trading::TradeLog>>(log);
        },
        [](const config::Configuration&, const std::string&) {
            return types::Result<std::shared_ptr<strategy::StateStore>>{};
        },
        [](const config::Configuration&, const std::string&) {
            return types::Result<strategy::RunnerOptions::StartingFillsLoader>(
                types::MakeError(types::ErrorCategory::kNotFound, "none"));
        });
    ASSERT_OK(runner);
    ASSERT_NE(raw_binance, nullptr);
    const std::string binance_prefix = raw_binance->ClientOrderIdPrefix();
    EXPECT_EQ(binance_prefix.rfind("kst-77-", 0), 0u);
    EXPECT_EQ(binance_prefix.size(), 12u);  // "kst-77-" + 4-char tag + "-"
    // Answered once the prefix is known: the acknowledgement must echo the
    // client order ID that was sent.
    binance_http->Push(
        "/api/v3/order",
        "{\"symbol\":\"BTCUSD\",\"orderId\":10,\"clientOrderId\":\"" +
            binance_prefix +
            "1\",\"price\":\"100.00\",\"origQty\":\"0.010\","
            "\"executedQty\":\"0\",\"cummulativeQuoteQty\":\"0\","
            "\"status\":\"NEW\",\"timeInForce\":\"GTC\",\"type\":\"LIMIT\","
            "\"side\":\"BUY\",\"stopPrice\":\"0.00\","
            "\"time\":1700000000000,\"updateTime\":1700000000000}");
    types::OrderRequest limit;
    limit.symbol = "BTC/USD";
    limit.side = types::Side::kBuy;
    limit.type = types::OrderType::kLimit;
    limit.quantity = D("0.01");
    limit.limit_price = D("100");
    ASSERT_OK(raw_binance->PlaceOrder(limit));
    const std::string sent_binance_cid = kestrel::testing::QueryValue(
        binance_http->To("/api/v3/order")[0].raw_query, "newClientOrderId");
    EXPECT_EQ(sent_binance_cid, binance_prefix + "1");
    EXPECT_EQ(trading::ParseClientOrderRunId(sent_binance_cid), 77);

    // 2. Kraken with [recording] enabled sets kst-<run_id>-<tag4>-1
    // (<= 18 chars).
    auto kraken_cfg = config::KrakenConfiguration::Parse(
        "[general]\nprovider='kraken'\nmode='live'\nsymbols=['BTC/USD']\n" +
            std::string(kSmaParams) +
            "[kraken]\nlive_trading=true\n[risk]\nmax_open_orders=5\n"
            "[recording]\nenabled=true\n",
        env);
    ASSERT_OK(kraken_cfg);
    auto kraken_http = std::make_shared<kestrel::testing::RoutedHttp>();
    // ResetDailyBaseline calls GetPositions (empty on spot, no HTTP), then we
    // place one order on raw_kraken.
    kraken_http->Push("/0/private/AddOrder",
                      R"({"error":[],"result":{"txid":["OKRK-1"]}})");
    trading::KrakenTradingVenue* raw_kraken = nullptr;
    auto kraken_log = std::make_shared<kestrel::testing::FakeTradeLog>();
    kraken_log->run_id = 88;
    auto kraken_runner = CreateRunner(
        "ma_crossover", *kraken_cfg,
        [&](const config::Configuration&) -> types::Result<Components> {
            trading::KrakenTradingVenue::Options opts;
            opts.counter_per_second = 100'000;
            opts.counter_burst = 100'000;
            opts.orders_per_second = 100'000;
            opts.order_burst = 100'000;
            auto v = std::make_unique<trading::KrakenTradingVenue>(
                *kraken_cfg->Credentials(), ds,
                std::vector<types::Symbol>{"BTC/USD"}, kraken_http, opts);
            raw_kraken = v.get();
            return Components{ds, std::move(v)};
        },
        [&](const config::Configuration&, const std::string&,
            const std::string&) {
            return types::Result<std::shared_ptr<trading::TradeLog>>(
                kraken_log);
        },
        [](const config::Configuration&, const std::string&) {
            return types::Result<std::shared_ptr<strategy::StateStore>>{};
        },
        [](const config::Configuration&, const std::string&) {
            return types::Result<strategy::RunnerOptions::StartingFillsLoader>(
                types::MakeError(types::ErrorCategory::kNotFound, "none"));
        });
    ASSERT_OK(kraken_runner);
    ASSERT_NE(raw_kraken, nullptr);
    const std::string kraken_prefix = raw_kraken->ClientOrderIdPrefix();
    EXPECT_EQ(kraken_prefix.rfind("kst-88-", 0), 0u);
    EXPECT_EQ(kraken_prefix.size(), 12u);
    auto krk_ack = raw_kraken->PlaceOrder(limit);
    ASSERT_OK(krk_ack);
    EXPECT_EQ(krk_ack->client_order_id, kraken_prefix + "1");
    EXPECT_LE(krk_ack->client_order_id.size(), 18u);
    EXPECT_EQ(trading::ParseClientOrderRunId(krk_ack->client_order_id), 88);

    // 3. PaperTradingVenue with [recording] enabled scopes order_id (and its
    // fills) to PAPER-<run_id>-O000001; unrecorded paper runs keep
    // PAPER-O000001.
    auto paper_cfg = config::BinanceUSConfiguration::Parse(
        WithTables(std::string(kSmaParams) + "[recording]\nenabled=true\n"),
        NoEnv());
    ASSERT_OK(paper_cfg);
    trading::PaperTradingVenue* raw_paper = nullptr;
    auto paper_log = std::make_shared<kestrel::testing::FakeTradeLog>();
    paper_log->run_id = 55;
    auto paper_runner = CreateRunner(
        "ma_crossover", *paper_cfg,
        [&](const config::Configuration&) -> types::Result<Components> {
            trading::PaperOptions popts;
            popts.initial_balances = {{"USD", D("10000")}};
            auto v = std::make_unique<trading::PaperTradingVenue>(ds, popts);
            raw_paper = v.get();
            return Components{ds, std::move(v)};
        },
        [&](const config::Configuration&, const std::string&,
            const std::string&) {
            return types::Result<std::shared_ptr<trading::TradeLog>>(paper_log);
        },
        [](const config::Configuration&, const std::string&) {
            return types::Result<std::shared_ptr<strategy::StateStore>>{};
        });
    ASSERT_OK(paper_runner);
    ASSERT_NE(raw_paper, nullptr);
    types::Quote q;
    q.symbol = "BTC/USD";
    q.bid = D("99");
    q.ask = D("100");
    q.received_time = types::FromEpochSeconds(1'700'000'000);
    raw_paper->OnQuote(q);
    types::OrderRequest market_buy;
    market_buy.symbol = "BTC/USD";
    market_buy.side = types::Side::kBuy;
    market_buy.type = types::OrderType::kMarket;
    market_buy.quantity = D("1");
    auto paper_ack = raw_paper->PlaceOrder(market_buy);
    ASSERT_OK(paper_ack);
    EXPECT_EQ(paper_ack->order_id, "PAPER-55-O000001");
    auto paper_fills = raw_paper->GetFills(types::Timestamp{});
    ASSERT_OK(paper_fills);
    ASSERT_EQ(paper_fills->size(), 1u);
    EXPECT_EQ((*paper_fills)[0].order_id, "PAPER-55-O000001");

    trading::PaperOptions unrecorded_opts;
    unrecorded_opts.initial_balances = {{"USD", D("10000")}};
    trading::PaperTradingVenue unrecorded_paper(ds, unrecorded_opts);
    unrecorded_paper.OnQuote(q);
    auto plain_ack = unrecorded_paper.PlaceOrder(market_buy);
    ASSERT_OK(plain_ack);
    EXPECT_EQ(plain_ack->order_id, "PAPER-O000001");
}

TEST(Config, BinanceUSConfigParsesWsApiUrlAndRejectsNonStrings) {
    auto defaults = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nsymbols=['ZEC/USDT']\n", NoEnv());
    ASSERT_OK(defaults);
    EXPECT_EQ(defaults->RestUrl(), "https://api.binance.us");
    EXPECT_EQ(defaults->WsUrl(), "wss://stream.binance.us:9443");
    EXPECT_EQ(defaults->WsApiUrl(), "wss://ws-api.binance.us:443/ws-api/v3");

    auto custom = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='live'\nsymbols=['ZEC/USDT']\n"
        "[binanceus]\nrest_url='https://rest.binance.test'\n"
        "ws_url='wss://stream.binance.test:9443'\n"
        "ws_api_url='wss://ws-api.binance.test:9443/ws-api/v3'\n",
        NoEnv({{"KESTREL_BINANCEUS_API_KEY", "k"},
               {"KESTREL_BINANCEUS_API_SECRET", "s"}}));
    ASSERT_OK(custom);
    EXPECT_EQ(custom->RestUrl(), "https://rest.binance.test");
    EXPECT_EQ(custom->WsUrl(), "wss://stream.binance.test:9443");
    EXPECT_EQ(custom->WsApiUrl(), "wss://ws-api.binance.test:9443/ws-api/v3");

    auto components = CreateComponents(*custom);
    ASSERT_OK(components);
    EXPECT_EQ(components->data_source->Name(), "binanceus");
    EXPECT_EQ(components->venue->Name(), "binanceus");

    auto ds = CreateDataSource(*custom);
    ASSERT_OK(ds);
    EXPECT_EQ((*ds)->Name(), "binanceus");

    auto bad = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nsymbols=['ZEC/USDT']\n"
        "[binanceus]\nws_api_url = 123\n",
        NoEnv());
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().category, types::ErrorCategory::kInvalidArgument);

    auto empty_url = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nsymbols=['ZEC/USDT']\n"
        "[binanceus]\nws_api_url = ''\n",
        NoEnv());
    ASSERT_FALSE(empty_url.has_value());
    EXPECT_EQ(empty_url.error().category,
              types::ErrorCategory::kInvalidArgument);
}

TEST(Config, ParamTextAcceptsStringArraysAndRejectsBadArrays) {
    auto ok = config::BinanceUSConfiguration::Parse(
        WithTables("[strategy]\nsymbols=['IWM', 'TLT']\n"), NoEnv());
    ASSERT_OK(ok);
    EXPECT_FALSE(ok->HasMultiStrategies());
    EXPECT_TRUE(ok->GetStrategies().empty());
    EXPECT_EQ(ok->GetStrategyParams().at("symbols"), "IWM,TLT");

    auto one = config::BinanceUSConfiguration::Parse(
        WithTables("[strategy]\nsymbols=['SPY']\n"), NoEnv());
    ASSERT_OK(one);
    EXPECT_EQ(one->GetStrategyParams().at("symbols"), "SPY");

    for (const char* bad :
         {"[strategy]\nsymbols=[]\n", "[strategy]\nsymbols=['IWM', '']\n",
          "[strategy]\nsymbols=['IWM,TLT']\n",
          "[strategy]\nsymbols=['IWM', 'TLT,AGG']\n",
          "[strategy]\nextra={ a = 1 }\n"}) {
        auto res =
            config::BinanceUSConfiguration::Parse(WithTables(bad), NoEnv());
        ASSERT_FALSE(res.has_value()) << bad;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument)
            << bad;
    }

    // Non-string arrays still enforce whole-number elements with the existing
    // diagnostic.
    for (const char* non_whole :
         {"[strategy]\nlookbacks=[5, -1]\n", "[strategy]\nsymbols=['IWM', 5]\n",
          "[strategy]\nsymbols=[5, 'IWM']\n"}) {
        auto res = config::BinanceUSConfiguration::Parse(WithTables(non_whole),
                                                         NoEnv());
        ASSERT_FALSE(res.has_value()) << non_whole;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument);
        EXPECT_NE(res.error().message.find("must be an array of whole numbers"),
                  std::string::npos)
            << res.error().message;
    }
}

TEST(Config, MultiStrategyParsesSlotsDefaultsLabelsAndDerivesSymbols) {
    const std::string toml = R"(
[general]
provider = "schwab"
mode     = "live"

[risk]
max_total_notional    = "25000"
max_daily_loss        = "400"
max_drawdown_close    = "1000"
max_order_notional    = "3000"
max_position_notional = "6000"

[risk.spy_mr]
max_order_notional     = "5000"
max_position_notional  = "10000"
max_consecutive_losses = 3

[[strategies]]
label      = "spy_mr"
strategy   = "mean_reversion"
symbol     = "spy"
timeframe  = "1d"
quantity   = "15"
oversold   = 10
overbought = 0

[[strategies]]
label      = "qqq_mr"
strategy   = "mean_reversion"
symbol     = "QQQ"
timeframe  = "1d"
quantity   = "10"

[[strategies]]
strategy        = "trend_ensemble"
symbols         = ["iwm", "TLT"]
timeframe       = "1d"
days_per_year   = 252
lookbacks       = [5, 20]
adopt_holdings  = true
allocation      = "10000"
invest_fraction = "0.95"
)";
    auto cfg = config::SchwabConfiguration::Parse(toml, NoEnv());
    ASSERT_OK(cfg);
    EXPECT_TRUE(cfg->HasMultiStrategies());
    EXPECT_TRUE(cfg->GetStrategyParams().empty());
    EXPECT_EQ(cfg->GetSymbols(),
              (std::vector<types::Symbol>{"SPY", "QQQ", "IWM", "TLT"}));

    const auto& slots = cfg->GetStrategies();
    ASSERT_EQ(slots.size(), 3u);
    EXPECT_EQ(slots[0].strategy, "mean_reversion");
    EXPECT_EQ(slots[0].label, "spy_mr");
    EXPECT_EQ(slots[0].params.at("symbol"), "spy");
    EXPECT_EQ(slots[0].params.at("quantity"), "15");
    EXPECT_EQ(slots[0].params.at("oversold"), "10");
    EXPECT_FALSE(slots[0].params.contains("strategy"));
    EXPECT_FALSE(slots[0].params.contains("label"));

    EXPECT_EQ(slots[1].strategy, "mean_reversion");
    EXPECT_EQ(slots[1].label, "qqq_mr");
    EXPECT_EQ(slots[1].params.at("symbol"), "QQQ");
    EXPECT_FALSE(slots[1].params.contains("strategy"));
    EXPECT_FALSE(slots[1].params.contains("label"));

    EXPECT_EQ(slots[2].strategy, "trend_ensemble");
    EXPECT_EQ(slots[2].label, "trend_ensemble");
    EXPECT_EQ(slots[2].params.at("symbols"), "iwm,TLT");
    EXPECT_EQ(slots[2].params.at("days_per_year"), "252");
    EXPECT_EQ(slots[2].params.at("lookbacks"), "5,20");
    EXPECT_EQ(slots[2].params.at("adopt_holdings"), "true");
    EXPECT_EQ(slots[2].params.at("allocation"), "10000");
    EXPECT_EQ(slots[2].params.at("invest_fraction"), "0.95");
    EXPECT_FALSE(slots[2].params.contains("strategy"));
    EXPECT_FALSE(slots[2].params.contains("label"));

    // Derived U preserves declaration order and deduplicates normalized
    // symbols.
    auto dedup = config::KrakenConfiguration::Parse(
        "[general]\nprovider='kraken'\n"
        "[[strategies]]\nlabel='s1'\nstrategy='trend_ensemble'\n"
        "symbols=['btc-usd', 'eth/usd']\n"
        "[[strategies]]\nlabel='s2'\nstrategy='momentum_rotation'\n"
        "symbols=['ETH_USD', 'sol-usd']\n",
        NoEnv());
    ASSERT_OK(dedup);
    EXPECT_EQ(dedup->GetSymbols(),
              (std::vector<types::Symbol>{"BTC/USD", "ETH/USD", "SOL/USD"}));

    // Inline array-of-tables syntax (at root, before [general]) and
    // LoadConfiguration dispatch also work.
    const auto dir =
        std::filesystem::temp_directory_path() / "kestrel-msr-config-test";
    std::filesystem::create_directories(dir);
    const auto path = dir / "multi.toml";
    {
        std::ofstream(path)
            << "strategies = [{ strategy = 'mean_reversion', symbol = 'SPY' }]"
            << "\n[general]\nprovider='databento'\n";
    }
    auto loaded = config::LoadConfiguration(path);
    std::filesystem::remove_all(dir);
    ASSERT_OK(loaded);
    EXPECT_TRUE((*loaded)->HasMultiStrategies());
    EXPECT_EQ((*loaded)->GetSymbols(), std::vector<types::Symbol>{"SPY"});
}

TEST(Config, MultiStrategyRejectsMutualExclusionAndWrongShapes) {
    for (const char* bad : {
             // Mutual exclusion between [strategy] and [[strategies]].
             "[general]\nprovider='kraken'\nsymbols=['BTC/USD']\n"
             "[strategy]\nsymbol='BTC/USD'\n"
             "[[strategies]]\nstrategy='breakout'\nsymbol='BTC/USD'\n",
             "[general]\nprovider='kraken'\nsymbols=['BTC/USD']\n"
             "[strategy]\n"
             "[[strategies]]\nstrategy='breakout'\nsymbol='BTC/USD'\n",
             "strategies = []\n"
             "[general]\nprovider='kraken'\nsymbols=['BTC/USD']\n"
             "[strategy]\nsymbol='BTC/USD'\n",
             // Empty or non-table [[strategies]] at the TOML root.
             "strategies = []\n"
             "[general]\nprovider='kraken'\nsymbols=['BTC/USD']\n",
             "[general]\nprovider='kraken'\nsymbols=['BTC/USD']\n"
             "[strategies]\nstrategy='breakout'\nsymbol='BTC/USD'\n",
             "strategies = 'breakout'\n"
             "[general]\nprovider='kraken'\nsymbols=['BTC/USD']\n",
             "strategies = ['breakout']\n"
             "[general]\nprovider='kraken'\nsymbols=['BTC/USD']\n",
             "strategies = [{ strategy = 'breakout', symbol = 'BTC/USD' }, 5]\n"
             "[general]\nprovider='kraken'\nsymbols=['BTC/USD']\n",
             // [[strategy]] typo for [[strategies]], and nested table in slot.
             "[general]\nprovider='kraken'\nsymbols=['BTC/USD']\n"
             "[[strategy]]\nsymbol='BTC/USD'\n",
             "[general]\nprovider='kraken'\n"
             "[[strategies]]\nstrategy='breakout'\nsymbol='BTC/USD'\n"
             "[strategies.nested]\nx=1\n",
         }) {
        auto res = config::KrakenConfiguration::Parse(bad, NoEnv());
        ASSERT_FALSE(res.has_value()) << bad;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument)
            << bad;
        EXPECT_EQ(res.error().message.find("[general]"), std::string::npos)
            << res.error().message;
    }
}

TEST(Config, MultiStrategyValidatesSlotStrategyLabelAndSymbols) {
    const auto parse = [](const std::string& body) {
        return config::BinanceUSConfiguration::Parse(
            "[general]\nprovider='binanceus'\n" + body, NoEnv());
    };

    // Valid 1-char and 64-char labels with A-Z, a-z, 0-9, '_' and '-'.
    const std::string label64(64, 'a');
    auto valid = parse(
        "[[strategies]]\nlabel='A'\nstrategy='breakout'\n"
        "symbol='BTC/USD'\n"
        "[[strategies]]\nlabel='Slot_2-Beta9'\n"
        "strategy='breakout'\nsymbol='ETH/USD'\n"
        "[[strategies]]\nlabel='" +
        label64 + "'\nstrategy='breakout'\nsymbol='SOL/USD'\n");
    ASSERT_OK(valid);
    ASSERT_EQ(valid->GetStrategies().size(), 3u);
    EXPECT_EQ(valid->GetStrategies()[0].label, "A");
    EXPECT_EQ(valid->GetStrategies()[1].label, "Slot_2-Beta9");
    EXPECT_EQ(valid->GetStrategies()[2].label, label64);

    // Invalid strategy field or non-string / empty / >64-char / bad-char label.
    const std::string label65(65, 'a');
    for (const std::string& bad : {
             std::string("[[strategies]]\nsymbol='BTC/USD'\n"),
             std::string("[[strategies]]\nstrategy=''\nsymbol='BTC/USD'\n"),
             std::string("[[strategies]]\nstrategy=123\nsymbol='BTC/USD'\n"),
             std::string("[[strategies]]\nstrategy='breakout'\nlabel=123\n"
                         "symbol='BTC/USD'\n"),
             std::string("[[strategies]]\nstrategy='breakout'\nlabel=true\n"
                         "symbol='BTC/USD'\n"),
             std::string("[[strategies]]\nstrategy='breakout'\nlabel=['a']\n"
                         "symbol='BTC/USD'\n"),
             std::string("[[strategies]]\nstrategy='breakout'\nlabel=''\n"
                         "symbol='BTC/USD'\n"),
             "[[strategies]]\nstrategy='breakout'\nlabel='" + label65 +
                 "'\nsymbol='BTC/USD'\n",
             "[[strategies]]\nstrategy='" + label65 + "'\nsymbol='BTC/USD'\n",
             std::string("[[strategies]]\nstrategy='breakout'\nlabel='spy.mr'\n"
                         "symbol='BTC/USD'\n"),
             std::string("[[strategies]]\nstrategy='breakout'\nlabel='spy/mr'\n"
                         "symbol='BTC/USD'\n"),
             std::string("[[strategies]]\nstrategy='breakout'\nlabel='spy mr'\n"
                         "symbol='BTC/USD'\n"),
             std::string("[[strategies]]\nstrategy='breakout'\nlabel='spy:mr'\n"
                         "symbol='BTC/USD'\n"),
             std::string("[[strategies]]\nstrategy='bad.name'\n"
                         "symbol='BTC/USD'\n"),
         }) {
        auto res = parse(bad);
        ASSERT_FALSE(res.has_value()) << bad;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument)
            << bad;
    }

    // Reserved labels: "slot" and every [risk] scalar key (explicit or
    // defaulted from strategy).
    for (const char* reserved : {
             "slot",
             "max_order_notional",
             "max_position_notional",
             "max_open_orders",
             "max_orders_per_minute",
             "max_daily_loss",
             "allowed_symbols",
             "max_price_age_ms",
             "max_orders_per_day",
             "max_consecutive_losses",
             "max_drawdown",
             "max_drawdown_close",
             "max_loss_per_position",
             "max_total_notional",
             "max_symbol_share",
             "max_quote_age_ms",
         }) {
        auto explicit_res =
            parse(std::string("[[strategies]]\nstrategy='breakout'\nlabel='") +
                  reserved + "'\nsymbol='BTC/USD'\n");
        ASSERT_FALSE(explicit_res.has_value()) << reserved;
        EXPECT_EQ(explicit_res.error().category,
                  types::ErrorCategory::kInvalidArgument)
            << reserved;

        auto default_res = parse(std::string("[[strategies]]\nstrategy='") +
                                 reserved + "'\nsymbol='BTC/USD'\n");
        ASSERT_FALSE(default_res.has_value()) << reserved;
        EXPECT_EQ(default_res.error().category,
                  types::ErrorCategory::kInvalidArgument)
            << reserved;
    }

    // Duplicate labels: explicit duplicate, two unlabeled entries of the same
    // strategy, and unlabeled + matching explicit label.
    for (const char* dup : {
             "[[strategies]]\nlabel='dup'\nstrategy='breakout'\n"
             "symbol='BTC/USD'\n"
             "[[strategies]]\nlabel='dup'\nstrategy='mean_reversion'\n"
             "symbol='ETH/USD'\n",
             "[[strategies]]\nstrategy='mean_reversion'\nsymbol='BTC/USD'\n"
             "[[strategies]]\nstrategy='mean_reversion'\nsymbol='ETH/USD'\n",
             "[[strategies]]\nstrategy='mean_reversion'\nsymbol='BTC/USD'\n"
             "[[strategies]]\nlabel='mean_reversion'\nstrategy='breakout'\n"
             "symbol='ETH/USD'\n",
         }) {
        auto res = parse(dup);
        ASSERT_FALSE(res.has_value()) << dup;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument)
            << dup;
    }

    // Explicit slot symbols: require exactly one of string `symbol` or
    // non-empty string-array `symbols`, with valid normalized symbols and bad
    // param values rejected.
    for (const char* bad_sym : {
             "[[strategies]]\nstrategy='breakout'\nquantity='1'\n",
             "[[strategies]]\nstrategy='breakout'\nsymbol='BTC/USD'\n"
             "symbols=['ETH/USD']\n",
             "[[strategies]]\nstrategy='breakout'\nsymbol=['BTC/USD']\n",
             "[[strategies]]\nstrategy='breakout'\nsymbol=123\n",
             "[[strategies]]\nstrategy='breakout'\nsymbol=''\n",
             "[[strategies]]\nstrategy='breakout'\nsymbol='BTC/USD,ETH/USD'\n",
             "[[strategies]]\nstrategy='breakout'\nsymbol='not valid!'\n",
             "[[strategies]]\nstrategy='trend_ensemble'\nsymbols='BTC/USD'\n",
             "[[strategies]]\nstrategy='trend_ensemble'\nsymbols=[]\n",
             "[[strategies]]\nstrategy='trend_ensemble'\nsymbols=[1, 2]\n",
             "[[strategies]]\nstrategy='trend_ensemble'\nsymbols=['']\n",
             "[[strategies]]\nstrategy='trend_ensemble'\n"
             "symbols=['BTC/USD,ETH/USD']\n",
             "[[strategies]]\nstrategy='trend_ensemble'\n"
             "symbols=['BTC/USD', 'not valid!']\n",
             "[[strategies]]\nstrategy='breakout'\nsymbol='BTC/USD'\n"
             "bad_param=[]\n",
             "[[strategies]]\nstrategy='breakout'\nsymbol='BTC/USD'\n"
             "bad_param=['a,b']\n",
         }) {
        auto res = parse(bad_sym);
        ASSERT_FALSE(res.has_value()) << bad_sym;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument)
            << bad_sym;
    }
}

TEST(Config, MultiStrategyValidatesExplicitGeneralSymbolsSuperset) {
    const std::string slots =
        "[[strategies]]\nlabel='spy_mr'\nstrategy='mean_reversion'\n"
        "symbol='SPY'\n"
        "[[strategies]]\nlabel='te'\nstrategy='trend_ensemble'\n"
        "symbols=['iwm', 'TLT']\n";

    // Explicit [general] symbols may include extra reference symbols beyond U.
    auto superset = config::SchwabConfiguration::Parse(
        "[general]\nprovider='schwab'\n"
        "symbols=['spy', 'IWM', 'tlt', 'AGG']\n" +
            slots,
        NoEnv());
    ASSERT_OK(superset);
    EXPECT_EQ(superset->GetSymbols(),
              (std::vector<types::Symbol>{"SPY", "IWM", "TLT", "AGG"}));

    // Missing any slot symbol from explicit [general] symbols fails.
    for (const char* bad_general : {
             "symbols=['SPY', 'IWM']\n",
             "symbols=['IWM', 'TLT']\n",
             "symbols=[]\n",
             "symbols='SPY'\n",
             "symbols=[123]\n",
             "symbols=['not valid!']\n",
         }) {
        auto res = config::SchwabConfiguration::Parse(
            std::string("[general]\nprovider='schwab'\n") + bad_general + slots,
            NoEnv());
        ASSERT_FALSE(res.has_value()) << bad_general;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument)
            << bad_general;
    }

    // Single-strategy mode still requires [general] symbols.
    auto single_no_syms = config::SchwabConfiguration::Parse(
        "[general]\nprovider='schwab'\n[strategy]\nsymbol='SPY'\n", NoEnv());
    ASSERT_FALSE(single_no_syms.has_value());
    EXPECT_EQ(single_no_syms.error().category,
              types::ErrorCategory::kInvalidArgument);
}

TEST(Config, MultiStrategyRiskValidatesLabelsPortfolioKeysAndAllowedSymbols) {
    const std::string base =
        "[general]\nprovider='schwab'\n"
        "symbols=['SPY', 'QQQ', 'IWM', 'TLT', 'AGG']\n"
        "[[strategies]]\nlabel='spy_mr'\nstrategy='mean_reversion'\n"
        "symbol='SPY'\n"
        "[[strategies]]\nlabel='qqq_mr'\nstrategy='mean_reversion'\n"
        "symbol='QQQ'\n"
        "[[strategies]]\nstrategy='trend_ensemble'\n"
        "symbols=['IWM', 'TLT']\n";

    // Account-level limits in [risk] + per-slot overrides (both relaxing and
    // tightening) + empty matched [risk.qqq_mr] subtable.
    auto ok = config::SchwabConfiguration::Parse(
        base +
            "[risk]\n"
            "max_total_notional='25000'\n"
            "max_symbol_share=0.5\n"
            "max_daily_loss='400'\n"
            "max_drawdown='800'\n"
            "max_drawdown_close='1000'\n"
            "max_order_notional='3000'\n"
            "max_position_notional='6000'\n"
            "max_open_orders=6\n"
            "allowed_symbols=['spy', 'QQQ', 'IWM', 'TLT', 'agg']\n"
            "[risk.spy_mr]\n"
            "max_order_notional='5000'\n"
            "max_position_notional='10000'\n"
            "max_loss_per_position='200'\n"
            "max_price_age_ms=5000\n"
            "max_quote_age_ms=3000\n"
            "max_open_orders=2\n"
            "max_orders_per_minute=4\n"
            "max_orders_per_day=10\n"
            "max_consecutive_losses=3\n"
            "allowed_symbols=['spy']\n"
            "[risk.qqq_mr]\n"
            "[risk.trend_ensemble]\n"
            "max_order_notional='1500'\n"
            "allowed_symbols=['iwm']\n",
        NoEnv());
    ASSERT_OK(ok);
    EXPECT_FALSE(ok->GetRiskOverrides().contains("qqq_mr"));
    ASSERT_TRUE(ok->GetRiskOverrides().contains("spy_mr"));
    EXPECT_FALSE(ok->GetRiskOverrides().at("spy_mr").max_total_notional);

    const auto spy = ok->GetRiskLimits("spy_mr");
    ASSERT_TRUE(spy.has_value());
    EXPECT_EQ(spy->max_total_notional, D("25000"));
    EXPECT_EQ(spy->max_order_notional, D("5000"));      // relaxed above 3000
    EXPECT_EQ(spy->max_position_notional, D("10000"));  // relaxed above 6000
    EXPECT_EQ(spy->max_open_orders, 2u);                // tightened below 6
    EXPECT_EQ(spy->max_consecutive_losses, 3u);
    EXPECT_EQ(spy->allowed_symbols, std::set<types::Symbol>{"SPY"});

    const auto qqq = ok->GetRiskLimits("qqq_mr");
    ASSERT_TRUE(qqq.has_value());
    EXPECT_EQ(qqq->max_order_notional, D("3000"));
    EXPECT_EQ(qqq->allowed_symbols,
              (std::set<types::Symbol>{"AGG", "IWM", "QQQ", "SPY", "TLT"}));

    const auto te = ok->GetRiskLimits("trend_ensemble");
    ASSERT_TRUE(te.has_value());
    EXPECT_EQ(te->max_order_notional, D("1500"));  // tightened below 3000
    EXPECT_EQ(te->allowed_symbols, std::set<types::Symbol>{"IWM"});

    // Unmatched [risk.<name>] (including empty subtables and non-unique
    // strategy type names) fails in [[strategies]] mode.
    for (const char* unmatched : {
             "[risk.unknown_slot]\nmax_open_orders=2\n",
             "[risk.unknown_slot]\n",
             "[risk]\nmax_open_orders=5\n[risk.unknown_slot]\n",
             "[risk.mean_reversion]\nmax_open_orders=2\n",
         }) {
        auto res =
            config::SchwabConfiguration::Parse(base + unmatched, NoEnv());
        ASSERT_FALSE(res.has_value()) << unmatched;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument)
            << unmatched;
    }

    // Account-only portfolio keys are rejected inside [risk.<label>].
    for (const char* portfolio_override : {
             "[risk.spy_mr]\nmax_total_notional='25000'\n",
             "[risk.spy_mr]\nmax_symbol_share=0.5\n",
             "[risk.spy_mr]\nmax_daily_loss='400'\n",
             "[risk.spy_mr]\nmax_drawdown='800'\n",
             "[risk.spy_mr]\nmax_drawdown_close='1000'\n",
         }) {
        auto res = config::SchwabConfiguration::Parse(base + portfolio_override,
                                                      NoEnv());
        ASSERT_FALSE(res.has_value()) << portfolio_override;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument)
            << portfolio_override;
    }

    // allowed_symbols validation for [risk.<label>] (must be non-empty subset
    // of S_i) and [risk] (must be non-empty subset of [general] symbols).
    for (const char* bad_allowed : {
             "[risk.spy_mr]\nallowed_symbols=[]\n",
             "[risk.spy_mr]\nmax_open_orders=2\nallowed_symbols=[]\n",
             "[risk.spy_mr]\nallowed_symbols=['QQQ']\n",
             "[risk.spy_mr]\nallowed_symbols=['AGG']\n",
             "[risk.trend_ensemble]\nallowed_symbols=[]\n",
             "[risk.trend_ensemble]\nallowed_symbols=['IWM', 'SPY']\n",
             "[risk]\nallowed_symbols=[]\n",
             "[risk]\nmax_open_orders=2\nallowed_symbols=[]\n",
             "[risk]\nallowed_symbols=['SPY', 'OUTSIDE']\n",
         }) {
        auto res =
            config::SchwabConfiguration::Parse(base + bad_allowed, NoEnv());
        ASSERT_FALSE(res.has_value()) << bad_allowed;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument)
            << bad_allowed;
    }

    // When [general] symbols is omitted, c.symbols == U, so [risk]
    // allowed_symbols rejects symbols outside U.
    auto derived_bad_allowed = config::SchwabConfiguration::Parse(
        "[general]\nprovider='schwab'\n"
        "[[strategies]]\nlabel='spy_mr'\nstrategy='mean_reversion'\n"
        "symbol='SPY'\n"
        "[risk]\nallowed_symbols=['SPY', 'AGG']\n",
        NoEnv());
    ASSERT_FALSE(derived_bad_allowed.has_value());
    EXPECT_EQ(derived_bad_allowed.error().category,
              types::ErrorCategory::kInvalidArgument);
}

TEST(Factory, ParamReaderSymbolsAndAllocationInPortfolioStrategies) {
    const std::string general =
        "[general]\nprovider='binanceus'\nmode='paper'\n"
        "symbols=['BTC/USD', 'ETH/USD', 'SOL/USD']\n";

    // Explicit symbols subset + allocation in single-strategy [strategy] mode.
    for (const char* name : {"trend_ensemble", "momentum_rotation"}) {
        const std::string extra =
            std::string(name) == "momentum_rotation" ? "top_n=1\n" : "";
        std::string toml = general;
        toml += "[strategy]\nsymbols=['eth-usd', 'SOL/USD']\n";
        toml += "allocation='5000'\n";
        toml += extra;
        auto cfg = config::BinanceUSConfiguration::Parse(toml, NoEnv());
        ASSERT_OK(cfg);
        auto built = CreateStrategy(name, *cfg);
        ASSERT_OK(built);
        EXPECT_EQ((*built)->Needs().symbols,
                  (std::vector<types::Symbol>{"ETH/USD", "SOL/USD"}));
    }

    // Legacy [strategy] mode still falls back to [general] symbols when
    // `symbols` is omitted.
    auto fallback_cfg = config::BinanceUSConfiguration::Parse(
        general + "[strategy]\ntop_n=2\n", NoEnv());
    ASSERT_OK(fallback_cfg);
    auto mr_fallback = CreateStrategy("momentum_rotation", *fallback_cfg);
    ASSERT_OK(mr_fallback);
    EXPECT_EQ((*mr_fallback)->Needs().symbols,
              (std::vector<types::Symbol>{"BTC/USD", "ETH/USD", "SOL/USD"}));

    // Symbol outside [general] symbols, duplicate symbols, negative allocation,
    // or malformed comma-separated symbols in StrategyParams fail.
    for (const char* bad_table : {
             "[strategy]\nsymbols=['BTC/USD', 'ADA/USD']\n",
             "[strategy]\nsymbols=['BTC/USD', 'btc-usd']\n",
             "[strategy]\nsymbols=['BTC/USD', 'ETH/USD']\nallocation='-1'\n",
         }) {
        auto cfg =
            config::BinanceUSConfiguration::Parse(general + bad_table, NoEnv());
        ASSERT_OK(cfg);
        auto te = CreateStrategy("trend_ensemble", *cfg);
        ASSERT_FALSE(te.has_value()) << bad_table;
        EXPECT_EQ(te.error().category, types::ErrorCategory::kInvalidArgument)
            << bad_table;
    }
    for (const char* bad_raw :
         {"", "BTC/USD,", ",BTC/USD", "BTC/USD,,ETH/USD"}) {
        auto te = CreateStrategy("trend_ensemble", *fallback_cfg,
                                 config::StrategyParams{{"symbols", bad_raw}});
        ASSERT_FALSE(te.has_value()) << bad_raw;
        EXPECT_EQ(te.error().category, types::ErrorCategory::kInvalidArgument);
    }

    // In [[strategies]] mode, implicit fallback to [general] symbols is
    // disabled: multi-symbol strategies reject `symbol = ...` and single-symbol
    // strategies reject `symbols = [...]`.
    for (const char* bad_slot : {
             "[[strategies]]\nstrategy='trend_ensemble'\nsymbol='BTC/USD'\n",
             "[[strategies]]\nstrategy='momentum_rotation'\nsymbol='BTC/USD'\n",
             "[[strategies]]\nstrategy='mean_reversion'\nsymbols=['BTC/USD']\n"
             "quantity='1'\n",
             "[[strategies]]\nstrategy='ma_crossover'\nsymbols=['BTC/USD']\n"
             "quantity='1'\n",
         }) {
        auto cfg =
            config::BinanceUSConfiguration::Parse(general + bad_slot, NoEnv());
        ASSERT_OK(cfg);
        auto session = BuildConfiguredSession(*cfg);
        ASSERT_FALSE(session.has_value()) << bad_slot;
        EXPECT_EQ(session.error().category,
                  types::ErrorCategory::kInvalidArgument)
            << bad_slot;
    }
}

TEST(Factory, BuildConfiguredSessionEnforcesDisjointSymbolsAndBaseAssets) {
    auto single =
        config::BinanceUSConfiguration::Parse(WithTables(kSmaParams), NoEnv());
    ASSERT_OK(single);
    auto non_multi = BuildConfiguredSession(*single);
    ASSERT_FALSE(non_multi.has_value());
    EXPECT_EQ(non_multi.error().category,
              types::ErrorCategory::kInvalidArgument);

    // Unknown strategy propagates kNotFound prefixed with slot label context.
    auto unknown = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\n"
        "[[strategies]]\nlabel='bad_slot'\nstrategy='no_such_strategy'\n"
        "symbol='BTC/USD'\n",
        NoEnv());
    ASSERT_OK(unknown);
    auto unknown_session = BuildConfiguredSession(*unknown);
    ASSERT_FALSE(unknown_session.has_value());
    EXPECT_EQ(unknown_session.error().category,
              types::ErrorCategory::kNotFound);
    EXPECT_NE(unknown_session.error().message.find("bad_slot"),
              std::string::npos);

    // Rule 1: disjoint normalized symbols and disjoint pair/bare base assets.
    for (const char* overlapping : {
             // Same normalized symbol BTC/USD across two slots.
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='BTC/USD'\nquantity='0.1'\n"
             "[[strategies]]\nlabel='s2'\nstrategy='mean_reversion'\n"
             "symbol='btc-usd'\nquantity='0.1'\n",
             // Shared pair base asset BTC (BTC/USD vs BTC/USDT).
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='BTC/USD'\nquantity='0.1'\n"
             "[[strategies]]\nlabel='s2'\nstrategy='mean_reversion'\n"
             "symbol='BTC/USDT'\nquantity='0.1'\n",
             // Shared bare + pair base asset SPY (SPY vs SPY/USD).
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='SPY'\nquantity='1'\n"
             "[[strategies]]\nlabel='s2'\nstrategy='mean_reversion'\n"
             "symbol='SPY/USD'\nquantity='1'\n",
             // Overlap inside a multi-symbol slot vs single-symbol slot.
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='ETH/USDT'\nquantity='1'\n"
             "[[strategies]]\nlabel='s2'\nstrategy='trend_ensemble'\n"
             "symbols=['BTC/USD', 'ETH/USD']\nallocation='5000'\n",
             // One slot's quote is another's base (ETH/BTC beside BTC/USD).
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='ETH/BTC'\nquantity='1'\n"
             "[[strategies]]\nlabel='s2'\nstrategy='mean_reversion'\n"
             "symbol='BTC/USD'\nquantity='0.1'\n",
         }) {
        auto cfg = config::BinanceUSConfiguration::Parse(overlapping, NoEnv());
        ASSERT_OK(cfg);
        auto res = BuildConfiguredSession(*cfg);
        ASSERT_FALSE(res.has_value()) << overlapping;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument)
            << overlapping;
    }
    {
        auto cfg = config::BinanceUSConfiguration::Parse(
            "[general]\nprovider='binanceus'\n"
            "[[strategies]]\nlabel='eth_btc'\nstrategy='ma_crossover'\n"
            "symbol='ETH/BTC'\nquantity='1'\n"
            "[[strategies]]\nlabel='btc_usd'\nstrategy='mean_reversion'\n"
            "symbol='BTC/USD'\nquantity='0.1'\n",
            NoEnv());
        ASSERT_OK(cfg);
        auto res = BuildConfiguredSession(*cfg);
        ASSERT_FALSE(res.has_value());
        EXPECT_NE(res.error().message.find(
                      "slot 'eth_btc' quotes in BTC, which slot 'btc_usd' "
                      "trades as a base asset"),
                  std::string::npos)
            << res.error().message;
    }

    // Valid 3-slot session + risk overrides + ordered deduplicated union U.
    auto valid_cfg = config::SchwabConfiguration::Parse(
        "[general]\nprovider='schwab'\nmode='live'\n"
        "symbols=['SPY', 'QQQ', 'IWM', 'TLT', 'AGG']\n"
        "[risk]\nmax_total_notional='25000'\nmax_order_notional='3000'\n"
        "[risk.spy_mr]\nmax_order_notional='5000'\n"
        "[[strategies]]\nlabel='spy_mr'\nstrategy='mean_reversion'\n"
        "symbol='SPY'\nquantity='15'\n"
        "[[strategies]]\nlabel='qqq_mr'\nstrategy='mean_reversion'\n"
        "symbol='QQQ'\nquantity='10'\n"
        "[[strategies]]\nstrategy='trend_ensemble'\n"
        "symbols=['IWM', 'TLT']\ndays_per_year=252\nallocation='10000'\n",
        NoEnv());
    ASSERT_OK(valid_cfg);
    auto session = BuildConfiguredSession(*valid_cfg);
    ASSERT_OK(session);
    ASSERT_EQ(session->slots.size(), 3u);
    EXPECT_EQ(session->symbols,
              (std::vector<types::Symbol>{"SPY", "QQQ", "IWM", "TLT"}));
    EXPECT_TRUE(session->has_effective_risk);
    ASSERT_TRUE(session->risk.has_value());
    EXPECT_EQ(session->risk->max_total_notional, D("25000"));
    EXPECT_EQ(session->slots[0].label, "spy_mr");
    EXPECT_EQ(session->slots[0].symbols, std::vector<types::Symbol>{"SPY"});
    EXPECT_EQ(session->slots[0].risk_overrides.max_order_notional, D("5000"));
    EXPECT_EQ(session->slots[2].label, "trend_ensemble");
    EXPECT_EQ(session->slots[2].allocation, D("10000"));
}

TEST(Factory, BuildConfiguredSessionEnforcesSharedQuoteAllocationRule) {
    // Fixed-size slots (quantity or risk_per_trade) sharing a quote asset do
    // not require allocation.
    auto fixed_ok = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\n"
        "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
        "symbol='BTC/USD'\nquantity='0.1'\n"
        "[[strategies]]\nlabel='s2'\nstrategy='breakout'\n"
        "symbol='ETH/USD'\nquantity='1'\nrisk_per_trade='25'\n",
        NoEnv());
    ASSERT_OK(fixed_ok);
    ASSERT_OK(BuildConfiguredSession(*fixed_ok));

    // Percentage-sizing slots on disjoint quote assets (USD vs BTC) allow
    // unset allocation == 0. (BTC cannot also be slot 1's base: one slot's
    // quote may not be another's base.)
    auto disjoint_quotes = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\n"
        "[[strategies]]\nlabel='usd_te'\nstrategy='trend_ensemble'\n"
        "symbols=['XRP/USD', 'ETH/USD']\n"
        "[[strategies]]\nlabel='btc_mr'\nstrategy='momentum_rotation'\n"
        "symbols=['SOL/BTC', 'ADA/BTC']\ntop_n=1\n",
        NoEnv());
    ASSERT_OK(disjoint_quotes);
    ASSERT_OK(BuildConfiguredSession(*disjoint_quotes));

    // Whenever >= 2 slots share a quote asset, every percentage-sizing slot on
    // that quote asset must configure allocation > 0 (even if its sibling uses
    // fixed quantity).
    for (const char* missing_alloc : {
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='BTC/USD'\nquantity='0.1'\n"
             "[[strategies]]\nlabel='te'\nstrategy='trend_ensemble'\n"
             "symbols=['ETH/USD', 'SOL/USD']\n",
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='BTC/USD'\nquantity='0.1'\n"
             "[[strategies]]\nlabel='mr'\nstrategy='momentum_rotation'\n"
             "symbols=['ETH/USD', 'SOL/USD']\ntop_n=1\nallocation='0'\n",
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='BTC/USD'\nquantity='0.1'\n"
             "[[strategies]]\nlabel='bo'\nstrategy='breakout'\n"
             "symbol='ETH/USD'\nquantity='5'\nrisk_fraction='0.02'\n",
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='BTC/USD'\ntarget_vol='0.25'\n"
             "[[strategies]]\nlabel='s2'\nstrategy='mean_reversion'\n"
             "symbol='ETH/USD'\nquantity='1'\n",
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='BTC/USD'\nquantity='0.1'\n"
             "[[strategies]]\nlabel='rev'\nstrategy='mean_reversion'\n"
             "symbol='ETH/USD'\ntarget_vol='0.20'\n",
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='BTC/USD'\nquantity='0.1'\n"
             "[[strategies]]\nlabel='sq'\nstrategy='squeeze_breakout'\n"
             "symbol='ETH/USD'\ntarget_vol='0.25'\n",
             "[general]\nprovider='binanceus'\n"
             "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
             "symbol='BTC/USD'\nquantity='0.1'\n"
             "[[strategies]]\nlabel='bo'\nstrategy='breakout'\n"
             "symbol='ETH/USD'\ntarget_vol='0.30'\n",
         }) {
        auto cfg =
            config::BinanceUSConfiguration::Parse(missing_alloc, NoEnv());
        ASSERT_OK(cfg);
        auto res = BuildConfiguredSession(*cfg);
        ASSERT_FALSE(res.has_value()) << missing_alloc;
        EXPECT_EQ(res.error().category, types::ErrorCategory::kInvalidArgument)
            << missing_alloc;
    }

    // With allocation > 0 configured on all percentage-sizing slots on USD,
    // they succeed (including uncapped target_vol slots).
    auto with_alloc = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\n"
        "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
        "symbol='BTC/USD'\ntarget_vol='0.25'\nvol_bars=45\nallocation='1000'\n"
        "[[strategies]]\nlabel='te'\nstrategy='trend_ensemble'\n"
        "symbols=['ETH/USD']\nallocation='4000'\n"
        "[[strategies]]\nlabel='mr'\nstrategy='momentum_rotation'\n"
        "symbols=['SOL/USD', 'DOT/USD']\ntop_n=1\nallocation='3000'\n"
        "[[strategies]]\nlabel='bo'\nstrategy='breakout'\n"
        "symbol='ADA/USD'\ntarget_vol='0.30'\nallocation='2000'\n"
        "[[strategies]]\nlabel='rev'\nstrategy='mean_reversion'\n"
        "symbol='XRP/USD'\ntarget_vol='0.20'\nallocation='1500'\n"
        "[[strategies]]\nlabel='sq'\nstrategy='squeeze_breakout'\n"
        "symbol='AVAX/USD'\ntarget_vol='0.25'\nallocation='1200'\n",
        NoEnv());
    ASSERT_OK(with_alloc);
    auto alloc_session = BuildConfiguredSession(*with_alloc);
    ASSERT_OK(alloc_session);
    EXPECT_EQ(alloc_session->slots[0].allocation,
              *types::Decimal::Parse("1000"));
    EXPECT_EQ(alloc_session->slots[3].allocation,
              *types::Decimal::Parse("2000"));
    EXPECT_EQ(alloc_session->slots[4].allocation,
              *types::Decimal::Parse("1500"));
    EXPECT_EQ(alloc_session->slots[5].allocation,
              *types::Decimal::Parse("1200"));

    // CreateStrategy parses target_vol, vol_bars, days_per_year and allocation
    // across all four single-symbol bar strategies, allows omitting quantity
    // when target_vol > 0, and rejects bad combinations.
    for (const char* strat :
         {"ma_crossover", "mean_reversion", "squeeze_breakout", "breakout"}) {
        auto ok_cfg = config::BinanceUSConfiguration::Parse(
            "[general]\nprovider='binanceus'\nsymbols=['BTC/USD']\n"
            "[strategy]\nsymbol='BTC/USD'\ntimeframe='1d'\n"
            "target_vol='0.25'\nvol_bars=30\ndays_per_year=252\n"
            "allocation='5000'\n",
            NoEnv());
        ASSERT_OK(ok_cfg);
        auto built = CreateStrategy(strat, *ok_cfg);
        ASSERT_TRUE(built.has_value())
            << strat << ": " << built.error().ToString();
        EXPECT_GE((*built)->Needs().warmup_bars, 31u) << strat;

        auto zero_tv_no_qty = config::BinanceUSConfiguration::Parse(
            "[general]\nprovider='binanceus'\nsymbols=['BTC/USD']\n"
            "[strategy]\nsymbol='BTC/USD'\ntarget_vol='0'\n",
            NoEnv());
        ASSERT_OK(zero_tv_no_qty);
        EXPECT_FALSE(CreateStrategy(strat, *zero_tv_no_qty).has_value())
            << strat;

        auto bad_dpy = config::BinanceUSConfiguration::Parse(
            "[general]\nprovider='binanceus'\nsymbols=['BTC/USD']\n"
            "[strategy]\nsymbol='BTC/USD'\ntimeframe='1h'\n"
            "target_vol='0.25'\ndays_per_year=252\n",
            NoEnv());
        ASSERT_OK(bad_dpy);
        EXPECT_FALSE(CreateStrategy(strat, *bad_dpy).has_value()) << strat;

        auto alloc_only = config::BinanceUSConfiguration::Parse(
            "[general]\nprovider='binanceus'\nsymbols=['BTC/USD']\n"
            "[strategy]\nsymbol='BTC/USD'\nquantity='1'\nallocation='1000'\n",
            NoEnv());
        ASSERT_OK(alloc_only);
        EXPECT_FALSE(CreateStrategy(strat, *alloc_only).has_value()) << strat;

        // use_paper_quote_asset = true uses [paper] default_quote_asset even on
        // mode = 'live' (single-strategy backtest / --sweep).
        auto live_empty_paper_quote = config::BinanceUSConfiguration::Parse(
            "[general]\nprovider='binanceus'\nmode='live'\nsymbols=['SPY']\n"
            "[paper]\ndefault_quote_asset=''\n"
            "[strategy]\nsymbol='SPY'\ntimeframe='1d'\ntarget_vol='0.25'\n",
            NoEnv());
        ASSERT_OK(live_empty_paper_quote);
        EXPECT_TRUE(CreateStrategy(strat, *live_empty_paper_quote,
                                   /*use_paper_quote_asset=*/false)
                        .has_value())
            << strat;
        EXPECT_FALSE(CreateStrategy(strat, *live_empty_paper_quote,
                                    /*use_paper_quote_asset=*/true)
                         .has_value())
            << strat;
        EXPECT_FALSE(CreateStrategy(strat, *live_empty_paper_quote,
                                    live_empty_paper_quote->GetStrategyParams(),
                                    /*use_paper_quote_asset=*/true)
                         .has_value())
            << strat;
    }

    // use_paper_quote_asset = true uses [paper] default_quote_asset even on a
    // mode = 'live' config: bare equity 'SPY' has quote 'USD' in live mode
    // (disjoint from 'BTC/USDT'), but quote 'USDT' in paper/backtest mode
    // (colliding with 'BTC/USDT' when trend_ensemble omits allocation).
    auto live_paper_quote = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='live'\n"
        "[paper]\ndefault_quote_asset='USDT'\n"
        "[[strategies]]\nlabel='eq'\nstrategy='ma_crossover'\n"
        "symbol='SPY'\nquantity='1'\n"
        "[[strategies]]\nlabel='te'\nstrategy='trend_ensemble'\n"
        "symbols=['BTC/USDT']\n",
        NoEnv());
    ASSERT_OK(live_paper_quote);
    EXPECT_TRUE(BuildConfiguredSession(*live_paper_quote,
                                       /*use_paper_quote_asset=*/false)
                    .has_value());
    auto bt_session = BuildConfiguredSession(*live_paper_quote,
                                             /*use_paper_quote_asset=*/true);
    ASSERT_FALSE(bt_session.has_value());
    EXPECT_EQ(bt_session.error().category,
              types::ErrorCategory::kInvalidArgument);
}

TEST(Factory, MultiSlotValidateForRunAndCreateComponentsActiveSymbols) {
    const auto env = NoEnv({{"KESTREL_BINANCEUS_API_KEY", "k"},
                            {"KESTREL_BINANCEUS_API_SECRET", "s"}});
    const std::string slots =
        "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
        "symbol='BTC/USD'\nquantity='0.01'\n"
        "[[strategies]]\nlabel='s2'\nstrategy='mean_reversion'\n"
        "symbol='ETH/USD'\nquantity='0.1'\n";

    auto paper_no_risk = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='paper'\n" + slots, NoEnv());
    ASSERT_OK(paper_no_risk);
    auto paper_session = BuildConfiguredSession(*paper_no_risk);
    ASSERT_OK(paper_session);
    EXPECT_FALSE(paper_session->has_effective_risk);
    ASSERT_OK(ValidateForRun(*paper_no_risk, *paper_session));

    auto live_no_risk = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='live'\n" + slots, env);
    ASSERT_OK(live_no_risk);
    auto live_no_risk_session = BuildConfiguredSession(*live_no_risk);
    ASSERT_OK(live_no_risk_session);
    auto refused = ValidateForRun(*live_no_risk, *live_no_risk_session);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().category, types::ErrorCategory::kInvalidArgument);

    // Live mode passes ValidateForRun when at least one [risk.<label>] override
    // sets a limit, even without a global [risk] table.
    auto live_slot_risk = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='live'\n"
        "symbols=['BTC/USD', 'ETH/USD', 'SOL/USD']\n"
        "[risk.s1]\nmax_open_orders=2\n" +
            slots,
        env);
    ASSERT_OK(live_slot_risk);
    auto live_slot_session = BuildConfiguredSession(*live_slot_risk);
    ASSERT_OK(live_slot_session);
    EXPECT_FALSE(live_slot_session->risk.has_value());
    EXPECT_TRUE(live_slot_session->has_effective_risk);
    ASSERT_OK(ValidateForRun(*live_slot_risk, *live_slot_session));

    // CreateComponents(cfg, active_symbols) builds live venue filtered to U.
    auto comps = CreateComponents(*live_slot_risk, live_slot_session->symbols);
    ASSERT_OK(comps);
    EXPECT_EQ(comps->venue->Name(), "binanceus");

    // Multi-slot ValidateForRun accepts Schwab's default live_trading=true and
    // refuses providers whose live venue is disabled or unimplemented with
    // kNotImplemented (NoLiveVenue).
    const std::string schwab_live_toml =
        "[general]\nprovider='schwab'\nmode='live'\n"
        "[risk]\nmax_open_orders=2\n"
        "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
        "symbol='SPY'\nquantity='1'\n";
    auto schwab_default =
        config::SchwabConfiguration::Parse(schwab_live_toml, NoEnv());
    ASSERT_OK(schwab_default);
    auto schwab_default_session = BuildConfiguredSession(*schwab_default);
    ASSERT_OK(schwab_default_session);
    ASSERT_OK(ValidateForRun(*schwab_default, *schwab_default_session));

    auto schwab_off = config::SchwabConfiguration::Parse(
        schwab_live_toml + "[schwab]\nlive_trading=false\n", NoEnv());
    ASSERT_OK(schwab_off);
    auto schwab_session = BuildConfiguredSession(*schwab_off);
    ASSERT_OK(schwab_session);
    auto schwab_val = ValidateForRun(*schwab_off, *schwab_session);
    ASSERT_FALSE(schwab_val.has_value());
    EXPECT_EQ(schwab_val.error().category,
              types::ErrorCategory::kNotImplemented);

    auto kraken_off = config::KrakenConfiguration::Parse(
        "[general]\nprovider='kraken'\nmode='live'\n"
        "[kraken]\nlive_trading=false\n"
        "[risk]\nmax_open_orders=2\n" +
            slots,
        NoEnv());
    ASSERT_OK(kraken_off);
    auto kraken_session = BuildConfiguredSession(*kraken_off);
    ASSERT_OK(kraken_session);
    auto kraken_val = ValidateForRun(*kraken_off, *kraken_session);
    ASSERT_FALSE(kraken_val.has_value());
    EXPECT_EQ(kraken_val.error().category,
              types::ErrorCategory::kNotImplemented);

    auto databento_live = config::DatabentoConfiguration::Parse(
        "[general]\nprovider='databento'\nmode='live'\n"
        "[risk]\nmax_open_orders=2\n"
        "[[strategies]]\nlabel='s1'\nstrategy='ma_crossover'\n"
        "symbol='SPY'\nquantity='1'\n",
        NoEnv());
    ASSERT_OK(databento_live);
    auto databento_session = BuildConfiguredSession(*databento_live);
    ASSERT_OK(databento_session);
    auto databento_val = ValidateForRun(*databento_live, *databento_session);
    ASSERT_FALSE(databento_val.has_value());
    EXPECT_EQ(databento_val.error().category,
              types::ErrorCategory::kNotImplemented);
}

TEST(Factory, MultiSlotCreateRunnerWiresLogsRunIdsStateAndAccountSync) {
    const auto env = NoEnv(
        {{"KESTREL_BINANCEUS_API_KEY", "k"},
         {"KESTREL_BINANCEUS_API_SECRET", "s"},
         {"KESTREL_KRAKEN_API_KEY", "k"},
         {"KESTREL_KRAKEN_API_SECRET",
          "kQH5HW/8p1uGOVjbgWA7FunAmGO8lsSUXNsu3eow76sz84Q18fWxnyRzBHCd3pd5nE9q"
          "a99HAZtuZuj6F1huXg=="}});

    const std::string two_slots =
        "[[strategies]]\nlabel='btc_ma'\nstrategy='ma_crossover'\n"
        "symbol='BTC/USD'\nquantity='0.01'\n"
        "[[strategies]]\nlabel='eth_sb'\nstrategy='squeeze_breakout'\n"
        "symbol='ETH/USD'\nquantity='0.1'\n";

    // Paper run without risk limits has no RiskGate; passing a single-strategy
    // name to CreateRunner when [[strategies]] is configured fails.
    auto paper_plain = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='paper'\n" + two_slots, NoEnv());
    ASSERT_OK(paper_plain);
    FakeComponents plain_fake;
    EXPECT_EQ(CreateRunner("ma_crossover", *paper_plain, plain_fake.Factory())
                  .error()
                  .category,
              types::ErrorCategory::kInvalidArgument);
    auto plain_runner = CreateRunner(*paper_plain, plain_fake.Factory());
    ASSERT_OK(plain_runner);
    EXPECT_EQ((*plain_runner)->RiskGate(), nullptr);
    // Empty strategy_name delegates to multi-strategy CreateRunner.
    ASSERT_OK(CreateRunner("", *paper_plain, plain_fake.Factory()));

    // Slot-only risk override builds a RiskGate on the multi-slot Runner.
    auto slot_risk_cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='paper'\n"
        "[risk.btc_ma]\nmax_open_orders=2\n" +
            two_slots,
        NoEnv());
    ASSERT_OK(slot_risk_cfg);
    FakeComponents risk_fake;
    auto gated_runner = CreateRunner(*slot_risk_cfg, risk_fake.Factory());
    ASSERT_OK(gated_runner);
    EXPECT_NE((*gated_runner)->RiskGate(), nullptr);

    // Direct 1-arg CreateRunner(cfg) and 2-arg CreateRunner(cfg, session)
    // overloads (used by RunCommand) plus BuildMultiSlotRunner guards.
    auto direct_one_arg = CreateRunner(*paper_plain);
    ASSERT_OK(direct_one_arg);
    EXPECT_EQ((*direct_one_arg)->RiskGate(), nullptr);

    auto prebuilt_session = BuildConfiguredSession(*slot_risk_cfg);
    ASSERT_OK(prebuilt_session);
    auto direct_two_arg =
        CreateRunner(*slot_risk_cfg, std::move(*prebuilt_session));
    ASSERT_OK(direct_two_arg);
    EXPECT_NE((*direct_two_arg)->RiskGate(), nullptr);

    ConfiguredSession empty_session;
    auto empty_err = CreateRunner(*paper_plain, std::move(empty_session));
    ASSERT_FALSE(empty_err.has_value());
    EXPECT_EQ(empty_err.error().category,
              types::ErrorCategory::kInvalidArgument);

    auto null_slot_session = BuildConfiguredSession(*paper_plain);
    ASSERT_OK(null_slot_session);
    null_slot_session->slots[0].strategy.reset();
    auto null_err = CreateRunner(*paper_plain, std::move(*null_slot_session));
    ASSERT_FALSE(null_err.has_value());
    EXPECT_EQ(null_err.error().category,
              types::ErrorCategory::kInvalidArgument);

    // Unrecorded live spot multi-slot gate_basis: asks make_account_fills once
    // when any slot may adopt (adopt_holdings = true) with effective risk and
    // [database] (warning rather than failing on DB error), and never asks when
    // no slot may adopt.
    auto live_non_adopting = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='live'\n"
        "[database]\nhost='db.local'\n"
        "[risk.te]\nmax_open_orders=2\n"
        "[[strategies]]\nlabel='btc_ma'\nstrategy='ma_crossover'\n"
        "symbol='BTC/USD'\nquantity='0.01'\n"
        "[[strategies]]\nlabel='te'\nstrategy='trend_ensemble'\n"
        "symbols=['ETH/USD', 'SOL/USD']\nallocation='5000'\n"
        "adopt_holdings=false\n",
        env);
    ASSERT_OK(live_non_adopting);
    FakeComponents non_adopt_fake;
    int non_adopt_fills_asked = 0;
    using FillsResult =
        types::Result<strategy::RunnerOptions::StartingFillsLoader>;
    ASSERT_OK(CreateRunner(
        *live_non_adopting, non_adopt_fake.Factory(), OpenTradeLog,
        OpenStateStore, [&](const config::Configuration&, const std::string&) {
            ++non_adopt_fills_asked;
            return FillsResult{};
        }));
    EXPECT_EQ(non_adopt_fills_asked, 0);

    auto live_adopting = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='live'\n"
        "[database]\nhost='db.local'\n"
        "[risk.te]\nmax_open_orders=2\n"
        "[[strategies]]\nlabel='btc_ma'\nstrategy='ma_crossover'\n"
        "symbol='BTC/USD'\nquantity='0.01'\n"
        "[[strategies]]\nlabel='te'\nstrategy='trend_ensemble'\n"
        "symbols=['ETH/USD', 'SOL/USD']\nallocation='5000'\n"
        "adopt_holdings=true\n",
        env);
    ASSERT_OK(live_adopting);
    FakeComponents adopt_fake;
    int adopt_fills_asked = 0;
    ASSERT_OK(CreateRunner(
        *live_adopting, adopt_fake.Factory(), OpenTradeLog, OpenStateStore,
        [&](const config::Configuration&, const std::string&) {
            ++adopt_fills_asked;
            return types::Result<strategy::RunnerOptions::StartingFillsLoader>(
                types::MakeError(types::ErrorCategory::kNetwork, "db down"));
        }));
    EXPECT_EQ(adopt_fills_asked, 1);

    // Per-slot TradeLog + SetSymbolRunId on BinanceUS, Kraken, and Paper, plus
    // single OpenAccountFills (with account_symbols = GetSymbols() >= U) and
    // single OpenAccountSync across multiple slots.
    auto ds = std::make_shared<backtest::ReplayDataSource>();
    ds->SetSymbolInfo({"BTC/USD", D("0.01"), D("0.001"), D("0.001"), D("1")});
    ds->SetSymbolInfo({"ETH/USD", D("0.01"), D("0.001"), D("0.001"), D("1")});

    auto binance_cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='live'\n"
        "symbols=['BTC/USD', 'ETH/USD', 'SOL/USD']\n"
        "[risk]\nmax_open_orders=5\n"
        "[recording]\nenabled=true\n" +
            two_slots,
        env);
    ASSERT_OK(binance_cfg);
    auto binance_http = std::make_shared<kestrel::testing::RoutedHttp>();
    binance_http->Push("/api/v3/time", "{\"serverTime\":1700000000000}");
    trading::BinanceUSTradingVenue* raw_binance = nullptr;

    std::vector<std::string> log_labels;
    int fills_calls = 0;
    int sync_calls = 0;
    auto binance_runner = CreateRunner(
        *binance_cfg,
        [&](const config::Configuration&) -> types::Result<Components> {
            trading::BinanceUSApi::Options opts;
            opts.weight_per_second = 100'000;
            opts.weight_burst = 100'000;
            opts.orders_per_second = 100'000;
            opts.order_burst = 100'000;
            auto v = std::make_unique<trading::BinanceUSTradingVenue>(
                config::BinanceUSCredentials{"k", "s"}, ds,
                std::vector<types::Symbol>{"BTC/USD", "ETH/USD"}, binance_http,
                opts);
            raw_binance = v.get();
            return Components{ds, std::move(v)};
        },
        [&](const config::Configuration&, const std::string& label,
            const std::string& venue) {
            EXPECT_EQ(venue, "binanceus");
            log_labels.push_back(label);
            auto l = std::make_shared<kestrel::testing::FakeTradeLog>();
            l->run_id = label == "btc_ma" ? 101 : 202;
            return types::Result<std::shared_ptr<trading::TradeLog>>(l);
        },
        [](const config::Configuration&, const std::string&) {
            return types::Result<std::shared_ptr<strategy::StateStore>>(
                types::MakeError(types::ErrorCategory::kInternal, "not asked"));
        },
        [&](const config::Configuration&, const std::string& venue) {
            ++fills_calls;
            EXPECT_EQ(venue, "binanceus");
            return types::Result<strategy::RunnerOptions::StartingFillsLoader>(
                types::MakeError(types::ErrorCategory::kNotFound, "no db"));
        },
        [&](const config::Configuration&,
            const std::shared_ptr<trading::TradingVenue>&) {
            ++sync_calls;
            return types::Result<strategy::RunnerOptions::AccountSync>(
                strategy::RunnerOptions::AccountSync([] {
                    return types::Result<types::FillSync>(types::FillSync{});
                }));
        });
    ASSERT_OK(binance_runner);
    EXPECT_EQ(log_labels, (std::vector<std::string>{"btc_ma", "eth_sb"}));
    EXPECT_EQ(fills_calls, 1);
    EXPECT_EQ(sync_calls, 1);
    ASSERT_NE(raw_binance, nullptr);
    const std::string tag4 = raw_binance->ClientOrderIdPrefix().substr(4, 4);
    EXPECT_TRUE(raw_binance->OwnsClientOrderId("kst-101-" + tag4 + "-1"));
    EXPECT_TRUE(raw_binance->OwnsClientOrderId("kst-202-" + tag4 + "-2"));
    EXPECT_FALSE(raw_binance->OwnsClientOrderId("kst-999-" + tag4 + "-1"));

    binance_http->Push("/api/v3/order/test", "{}");
    binance_http->Push("/api/v3/order/test", "{}");
    types::OrderRequest limit_btc;
    limit_btc.symbol = "BTC/USD";
    limit_btc.side = types::Side::kBuy;
    limit_btc.type = types::OrderType::kLimit;
    limit_btc.quantity = D("0.01");
    limit_btc.limit_price = D("100");
    types::OrderRequest limit_eth = limit_btc;
    limit_eth.symbol = "ETH/USD";
    ASSERT_OK(raw_binance->TestOrder(limit_btc));
    ASSERT_OK(raw_binance->TestOrder(limit_eth));
    const auto test_reqs = binance_http->To("/api/v3/order/test");
    ASSERT_EQ(test_reqs.size(), 2u);
    EXPECT_EQ(kestrel::testing::QueryValue(test_reqs[0].raw_query,
                                           "newClientOrderId"),
              "kst-101-" + tag4 + "-1");
    EXPECT_EQ(kestrel::testing::QueryValue(test_reqs[1].raw_query,
                                           "newClientOrderId"),
              "kst-202-" + tag4 + "-2");

    // KrakenTradingVenue stamps per-symbol run_id (301 vs 302) and owns both.
    auto kraken_cfg = config::KrakenConfiguration::Parse(
        "[general]\nprovider='kraken'\nmode='live'\n"
        "[kraken]\nlive_trading=true\n"
        "[risk]\nmax_open_orders=5\n"
        "[recording]\nenabled=true\n" +
            two_slots,
        env);
    ASSERT_OK(kraken_cfg);
    auto kraken_http = std::make_shared<kestrel::testing::RoutedHttp>();
    kraken_http->Push("/0/private/AddOrder",
                      R"({"error":[],"result":{"txid":["OKRK-1"]}})");
    kraken_http->Push("/0/private/AddOrder",
                      R"({"error":[],"result":{"txid":["OKRK-2"]}})");
    trading::KrakenTradingVenue* raw_kraken = nullptr;
    auto kraken_runner = CreateRunner(
        *kraken_cfg,
        [&](const config::Configuration&) -> types::Result<Components> {
            trading::KrakenTradingVenue::Options opts;
            opts.counter_per_second = 100'000;
            opts.counter_burst = 100'000;
            opts.orders_per_second = 100'000;
            opts.order_burst = 100'000;
            auto v = std::make_unique<trading::KrakenTradingVenue>(
                *kraken_cfg->Credentials(), ds,
                std::vector<types::Symbol>{"BTC/USD", "ETH/USD"}, kraken_http,
                opts);
            raw_kraken = v.get();
            return Components{ds, std::move(v)};
        },
        [&](const config::Configuration&, const std::string& label,
            const std::string& venue) {
            EXPECT_EQ(venue, "kraken");
            auto l = std::make_shared<kestrel::testing::FakeTradeLog>();
            l->run_id = label == "btc_ma" ? 301 : 302;
            return types::Result<std::shared_ptr<trading::TradeLog>>(l);
        },
        [](const config::Configuration&, const std::string&) {
            return types::Result<std::shared_ptr<strategy::StateStore>>(
                types::MakeError(types::ErrorCategory::kInternal, "not asked"));
        },
        [](const config::Configuration&, const std::string&) {
            return types::Result<strategy::RunnerOptions::StartingFillsLoader>(
                types::MakeError(types::ErrorCategory::kNotFound, "no db"));
        });
    ASSERT_OK(kraken_runner);
    ASSERT_NE(raw_kraken, nullptr);
    auto krk_btc = raw_kraken->PlaceOrder(limit_btc);
    auto krk_eth = raw_kraken->PlaceOrder(limit_eth);
    ASSERT_OK(krk_btc);
    ASSERT_OK(krk_eth);
    EXPECT_EQ(trading::ParseClientOrderRunId(krk_btc->client_order_id), 301);
    EXPECT_EQ(trading::ParseClientOrderRunId(krk_eth->client_order_id), 302);
    EXPECT_TRUE(raw_kraken->OwnsClientOrderId(krk_btc->client_order_id));
    EXPECT_TRUE(raw_kraken->OwnsClientOrderId(krk_eth->client_order_id));

    // Live run with a stateful slot (mean_reversion) refuses to start when no
    // StateStore is available.
    auto live_stateful_cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='live'\n"
        "[risk]\nmax_open_orders=5\n"
        "[[strategies]]\nlabel='btc_ma'\nstrategy='ma_crossover'\n"
        "symbol='BTC/USD'\nquantity='0.01'\n"
        "[[strategies]]\nlabel='eth_mr'\nstrategy='mean_reversion'\n"
        "symbol='ETH/USD'\nquantity='0.1'\n",
        env);
    ASSERT_OK(live_stateful_cfg);
    FakeComponents stateful_fake;
    auto refused_state = CreateRunner(
        *live_stateful_cfg, stateful_fake.Factory(), OpenTradeLog,
        [](const config::Configuration&, const std::string&) {
            return types::Result<std::shared_ptr<strategy::StateStore>>(
                types::MakeError(types::ErrorCategory::kNotFound, "no db"));
        });
    ASSERT_FALSE(refused_state.has_value());
    EXPECT_NE(refused_state.error().message.find("strategy state"),
              std::string::npos);

    // PaperTradingVenue stamps PAPER-401-... for BTC/USD and PAPER-402-... for
    // ETH/USD, and stateful slots open StateStore once per session.
    auto paper_rec_cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='paper'\n"
        "[recording]\nenabled=true\n"
        "[[strategies]]\nlabel='btc_mm'\nstrategy='market_maker'\n"
        "symbol='BTC/USD'\nquantity='0.01'\nhalf_spread_bps=4\n"
        "max_inventory='0.1'\nloss_cap=true\nloss_cap_amount='5'\n"
        "[[strategies]]\nlabel='eth_mm'\nstrategy='market_maker'\n"
        "symbol='ETH/USD'\nquantity='0.05'\nhalf_spread_bps=4\n"
        "max_inventory='0.5'\nloss_cap=true\nloss_cap_amount='5'\n",
        NoEnv());
    ASSERT_OK(paper_rec_cfg);
    trading::PaperTradingVenue* raw_paper = nullptr;
    int state_calls = 0;
    auto paper_runner = CreateRunner(
        *paper_rec_cfg,
        [&](const config::Configuration&) -> types::Result<Components> {
            trading::PaperOptions popts;
            popts.initial_balances = {{"USD", D("10000")}};
            auto v = std::make_unique<trading::PaperTradingVenue>(ds, popts);
            raw_paper = v.get();
            return Components{ds, std::move(v)};
        },
        [&](const config::Configuration&, const std::string& label,
            const std::string&) {
            auto l = std::make_shared<kestrel::testing::FakeTradeLog>();
            l->run_id = label == "btc_mm" ? 401 : 402;
            return types::Result<std::shared_ptr<trading::TradeLog>>(l);
        },
        [&](const config::Configuration&, const std::string&) {
            ++state_calls;
            return types::Result<std::shared_ptr<strategy::StateStore>>(
                types::MakeError(types::ErrorCategory::kNotFound, "no db"));
        });
    ASSERT_OK(paper_runner);
    EXPECT_EQ(state_calls, 1);
    ASSERT_NE(raw_paper, nullptr);
    for (const char* sym : {"BTC/USD", "ETH/USD"}) {
        types::Quote q;
        q.symbol = sym;
        q.bid = D("99");
        q.ask = D("100");
        q.received_time = types::FromEpochSeconds(1'700'000'000);
        raw_paper->OnQuote(q);
    }
    types::OrderRequest buy_btc;
    buy_btc.symbol = "BTC/USD";
    buy_btc.side = types::Side::kBuy;
    buy_btc.type = types::OrderType::kMarket;
    buy_btc.quantity = D("1");
    auto ack_btc = raw_paper->PlaceOrder(buy_btc);
    ASSERT_OK(ack_btc);
    EXPECT_EQ(ack_btc->order_id, "PAPER-401-O000001");

    types::OrderRequest buy_eth = buy_btc;
    buy_eth.symbol = "ETH/USD";
    auto ack_eth = raw_paper->PlaceOrder(buy_eth);
    ASSERT_OK(ack_eth);
    EXPECT_EQ(ack_eth->order_id, "PAPER-402-O000002");
}

TEST(Factory, MultiSlotAcquireLiveRunLockLocksOnlyActiveSlotUnionU) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("kestrel-msr-lock-test-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);

    const auto acct = NoEnv({{"KESTREL_BINANCEUS_API_KEY", "secret-key-msr"},
                             {"KESTREL_BINANCEUS_API_SECRET", "s1"}});

    // [general] symbols includes extra untraded SOL/USD beyond U = {BTC/USD,
    // ETH/USD}.
    const std::string body =
        "symbols=['BTC/USD', 'ETH/USD', 'SOL/USD']\n"
        "[risk]\nmax_open_orders=4\n"
        "[[strategies]]\nlabel='btc_ma'\nstrategy='ma_crossover'\n"
        "symbol='BTC/USD'\nquantity='0.01'\n"
        "[[strategies]]\nlabel='eth_mr'\nstrategy='mean_reversion'\n"
        "symbol='ETH/USD'\nquantity='0.1'\n";

    auto paper = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='paper'\n" + body, NoEnv());
    ASSERT_OK(paper);
    auto paper_lock = AcquireLiveRunLock(*paper, dir);
    ASSERT_OK(paper_lock);
    EXPECT_TRUE(paper_lock->Empty());

    auto live_multi = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\nmode='live'\n" + body, acct);
    ASSERT_OK(live_multi);
    EXPECT_EQ(
        AcquireLiveRunLock("ma_crossover", *live_multi, dir).error().category,
        types::ErrorCategory::kInvalidArgument);

    {
        auto held = AcquireLiveRunLock(*live_multi, dir);
        ASSERT_OK(held);
        EXPECT_FALSE(held->Empty());

        // BTC/USD, BTC/USDT (shared base BTC), and ETH/USD are locked.
        for (const char* blocked_sym : {"BTC/USD", "BTC/USDT", "ETH/USD"}) {
            auto single_cfg = config::BinanceUSConfiguration::Parse(
                std::string("[general]\nprovider='binanceus'\nmode='live'\n"
                            "symbols=['") +
                    blocked_sym +
                    "']\n[risk]\nmax_open_orders=2\n"
                    "[strategy]\nsymbol='" +
                    blocked_sym + "'\nquantity='0.01'\n",
                acct);
            ASSERT_OK(single_cfg);
            auto dup = AcquireLiveRunLock("ma_crossover", *single_cfg, dir);
            ASSERT_FALSE(dup.has_value()) << blocked_sym;
            EXPECT_EQ(dup.error().category, types::ErrorCategory::kRejected)
                << blocked_sym;
            EXPECT_NE(dup.error().message.find("strategy=btc_ma,eth_mr"),
                      std::string::npos)
                << dup.error().message;
        }

        // Untraded reference symbol SOL/USD in GetSymbols() \ U is NOT locked!
        auto sol_cfg = config::BinanceUSConfiguration::Parse(
            "[general]\nprovider='binanceus'\nmode='live'\n"
            "symbols=['SOL/USD']\n[risk]\nmax_open_orders=2\n"
            "[strategy]\nsymbol='SOL/USD'\nquantity='1'\n",
            acct);
        ASSERT_OK(sol_cfg);
        auto sol_lock = AcquireLiveRunLock("ma_crossover", *sol_cfg, dir);
        ASSERT_OK(sol_lock);
        EXPECT_FALSE(sol_lock->Empty());
    }

    // Empty strategy_name overload also delegates once lock is released.
    auto relocked = AcquireLiveRunLock("", *live_multi, dir);
    ASSERT_OK(relocked);
    EXPECT_FALSE(relocked->Empty());
    std::filesystem::remove_all(dir);
}

// With [[strategies]], ResolveRiskLimits takes slot labels: [risk.<label>]
// sections are checked against the labels, not the strategy registry.
TEST(Factory, ResolveRiskLimitsUsesSlotLabelsWithStrategies) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nprovider='binanceus'\n"
        "[risk]\nmax_order_notional='1000'\n"
        "[risk.btc_mr]\nmax_order_notional='500'\n"
        "[[strategies]]\nlabel='btc_mr'\nstrategy='mean_reversion'\n"
        "symbol='BTC/USD'\nquantity='0.1'\n"
        "[[strategies]]\nlabel='eth_mr'\nstrategy='mean_reversion'\n"
        "symbol='ETH/USD'\nquantity='0.1'\n",
        NoEnv());
    ASSERT_OK(cfg);
    auto btc = ResolveRiskLimits("btc_mr", *cfg);
    ASSERT_OK(btc);
    ASSERT_TRUE(btc->has_value());
    EXPECT_EQ((*btc)->max_order_notional, types::Decimal::FromInt(500));
    auto eth = ResolveRiskLimits("eth_mr", *cfg);
    ASSERT_OK(eth);
    ASSERT_TRUE(eth->has_value());
    EXPECT_EQ((*eth)->max_order_notional, types::Decimal::FromInt(1000));
}

TEST(Config, PaperAccountIsAName) {
    auto off = config::BinanceUSConfiguration::Parse(
        WithTables("[paper]\nslippage_bps=5\n"), NoEnv());
    ASSERT_OK(off);
    EXPECT_TRUE(off->GetPaperAccount().empty());
    auto on = config::BinanceUSConfiguration::Parse(
        WithTables("[paper]\naccount='btc'\n"), NoEnv());
    ASSERT_OK(on);
    EXPECT_EQ(on->GetPaperAccount(), "btc");
    for (const char* bad : {"[paper]\naccount=''\n", "[paper]\naccount=1\n",
                            "[paper]\naccount=true\n"}) {
        EXPECT_FALSE(
            config::BinanceUSConfiguration::Parse(WithTables(bad), NoEnv()))
            << bad;
    }
}

// [paper] account through CreateRunner, with the account kept in memory.
class FactoryPaperAccount : public ::testing::Test {
   protected:
    class MemoryAccount : public trading::PaperAccountStore {
       public:
        types::Result<void> Save(const trading::PaperAccountState& state,
                                 std::span<const NewFill>) override {
            saved = state;
            return {};
        }
        types::Result<void> Keep() override { return {}; }
        bool Lost() const override { return false; }
        std::optional<trading::PaperAccountState> saved;
    };
    class MemoryState : public strategy::StateStore {
       public:
        types::Result<std::optional<std::string>> Load(
            const std::string&) override {
            return std::optional<std::string>();
        }
        types::Result<void> Save(const std::string&,
                                 const std::string&) override {
            return {};
        }
        types::Result<void> Erase(const std::string&) override { return {}; }
    };
    class Source : public backtest::ReplayDataSource {
       public:
        std::string_view Name() const override { return "binanceus"; }
    };

    types::Result<std::unique_ptr<strategy::Runner>> Build(
        const std::string& strategy, const std::string& tables,
        const char* mode = "paper") {
        auto cfg = config::BinanceUSConfiguration::Parse(
            WithTables(tables, mode),
            NoEnv({{"KESTREL_BINANCEUS_API_KEY", "key"},
                   {"KESTREL_BINANCEUS_API_SECRET", "secret"}}));
        if (!cfg) {
            ADD_FAILURE() << cfg.error().ToString();
            return std::unexpected(cfg.error());
        }
        const auto components =
            [this](
                const config::Configuration& c) -> types::Result<Components> {
            auto data = std::make_shared<Source>();
            data->SetSymbolInfo(
                {"BTC/USD", D("0.01"), D("0.0001"), D("0.0001"), {}});
            auto paper = std::make_unique<trading::PaperTradingVenue>(
                data, c.GetPaperOptions());
            venue = paper.get();
            return Components{data, std::move(paper)};
        };
        const auto log = [this](const config::Configuration&,
                                const std::string&, const std::string&)
            -> types::Result<std::shared_ptr<trading::TradeLog>> {
            auto made = std::make_shared<kestrel::testing::FakeTradeLog>();
            made->run_id = ++runs;
            return std::shared_ptr<trading::TradeLog>(std::move(made));
        };
        const auto open = [this](const config::Configuration& c,
                                 const std::string& name,
                                 const std::vector<std::string>& strategies)
            -> types::Result<OpenedPaperAccount> {
            opened.push_back(c.GetPaperAccount() + "@" + name);
            labels = strategies;
            if (open_error) {
                return std::unexpected(*open_error);
            }
            OpenedPaperAccount account;
            account.store = store;
            account.resumed = resumed;
            account.state = std::make_shared<MemoryState>();
            account.link_run = [this](std::int64_t id) {
                linked.push_back(id);
            };
            return account;
        };
        return CreateRunner(strategy, *cfg, components, log, OpenStateStore,
                            OpenAccountFills, OpenAccountSync, open);
    }

    std::shared_ptr<MemoryAccount> store = std::make_shared<MemoryAccount>();
    std::optional<trading::PaperAccountState> resumed;
    std::optional<types::Error> open_error;
    trading::PaperTradingVenue* venue = nullptr;
    std::int64_t runs = 40;
    std::vector<std::string> opened;
    std::vector<std::string> labels;
    std::vector<std::int64_t> linked;
};

constexpr const char* kBreakoutOnAccount =
    "[strategy]\nsymbol='BTC/USD'\nquantity='0.01'\n"
    "[recording]\nenabled=true\n[paper]\naccount='btc'\n";

TEST_F(FactoryPaperAccount, OpensResumesAndLinksIt) {
    const auto first = Build("breakout", kBreakoutOnAccount);  // has `venue`
    ASSERT_OK(first);
    EXPECT_EQ(opened, std::vector<std::string>{"btc@binanceus"});
    EXPECT_EQ(labels, std::vector<std::string>{"breakout"});
    EXPECT_EQ(linked, std::vector<std::int64_t>{41});
    // Only a run that gets to its start saves.
    EXPECT_FALSE(store->saved);
    ASSERT_OK(venue->ClaimAccount());
    ASSERT_TRUE(store->saved);
    EXPECT_EQ(store->saved->balances.at("USD"), D("10000"));

    resumed = store->saved;
    resumed->balances["USD"] = D("9000");
    resumed->balances["BTC"] = D("0.01");
    resumed->positions = {{"BTC/USD", D("0.01"), D("100000"), D("0")}};
    const auto runner = Build("breakout", kBreakoutOnAccount);
    ASSERT_OK(runner);
    EXPECT_EQ(venue->GetPositions()->at(0).quantity, D("0.01"));
    EXPECT_EQ(venue->Account().balances.at("USD"), D("9000"));
}

TEST_F(FactoryPaperAccount, UnsetNoneIsOpened) {
    ASSERT_OK(Build("breakout", kSmaParams));
    EXPECT_TRUE(opened.empty());
    EXPECT_FALSE(store->saved);
}

TEST_F(FactoryPaperAccount, RefusesWhatItCannotGoOnWith) {
    // A strategy that would leave the account's position unmanaged.
    auto refused = Build("ma_crossover",
                         std::string(kSmaParams) + "[paper]\naccount='btc'\n");
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().category, types::ErrorCategory::kInvalidArgument);
    EXPECT_TRUE(opened.empty());
    // Coins no fill bought: the saved account could not say what they cost.
    refused = Build("breakout", std::string(kBreakoutOnAccount) +
                                    "initial_balances={USD='1000',BTC='1'}\n");
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().message.find("holds BTC"), std::string::npos);
    EXPECT_TRUE(opened.empty());
    // A position in what the run does not trade.
    resumed.emplace().balances = {{"USD", D("1")}, {"ETH", D("1")}};
    resumed->positions = {{"ETH/USD", D("1"), D("100"), D("0")}};
    refused = Build("breakout", kBreakoutOnAccount);
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().message.find("ETH/USD"), std::string::npos);
    EXPECT_FALSE(store->saved);
    // One that cannot be opened: no fresh account in its place.
    open_error = types::MakeError(types::ErrorCategory::kParse, "junk").error();
    refused = Build("breakout", kBreakoutOnAccount);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().category, types::ErrorCategory::kParse);
    EXPECT_TRUE(linked.empty());
}

TEST_F(FactoryPaperAccount, SeveralStrategiesShareIt) {
    ASSERT_OK(Build("",
                    "[[strategies]]\nstrategy='breakout'\nlabel='a'\n"
                    "symbol='BTC/USD'\nquantity='0.01'\n"
                    "[[strategies]]\nstrategy='breakout'\nlabel='b'\n"
                    "symbol='ETH/USD'\nquantity='0.1'\n"
                    "[recording]\nenabled=true\n[paper]\naccount='both'\n"));
    EXPECT_EQ(labels, (std::vector<std::string>{"a=breakout", "b=breakout"}));
    EXPECT_EQ(linked, (std::vector<std::int64_t>{41, 42}));
}

TEST(Factory, APaperAccountNeedsADatabase) {
    auto cfg = config::BinanceUSConfiguration::Parse(
        WithTables("[paper]\naccount='btc'\n"), NoEnv());
    ASSERT_OK(cfg);
    const auto opened = OpenPaperAccount(*cfg, "binanceus", {"breakout"});
    ASSERT_FALSE(opened);
    EXPECT_EQ(opened.error().category, types::ErrorCategory::kInvalidArgument);
}

}  // namespace
