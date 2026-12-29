#include "kestrel/config/configuration.hpp"

#include <spdlog/spdlog.h>
#include <sys/stat.h>

#include <algorithm>
#include <limits>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <toml++/toml.hpp>

#include "kestrel/net/alerts.hpp"

namespace kestrel::config {

using types::Decimal;
using types::ErrorCategory;
using types::MakeError;
using types::Result;

std::string_view ToString(Mode m) {
    return m == Mode::kPaper ? "paper" : "live";
}

std::string_view ToString(Provider p) {
    switch (p) {
        case Provider::kSchwab:
            return "schwab";
        case Provider::kKraken:
            return "kraken";
        case Provider::kBinanceUS:
            return "binanceus";
        case Provider::kDatabento:
            return "databento";
        case Provider::kIbkr:
            return "ibkr";
    }
    return "unknown";
}

std::vector<std::string> AlertSecrets(const Configuration& config) {
    std::vector<std::string> secrets;
    if (const auto& database = config.GetDatabase()) {
        secrets.push_back(database->password);
    }
    if (const auto* kraken = dynamic_cast<const KrakenConfiguration*>(&config);
        kraken && kraken->Credentials()) {
        secrets.push_back(kraken->Credentials()->api_key);
        secrets.push_back(kraken->Credentials()->api_secret);
    }
    if (const auto* binance =
            dynamic_cast<const BinanceUSConfiguration*>(&config);
        binance && binance->Credentials()) {
        secrets.push_back(binance->Credentials()->api_key);
        secrets.push_back(binance->Credentials()->api_secret);
    }
    if (const auto* schwab = dynamic_cast<const SchwabConfiguration*>(&config);
        schwab && schwab->Credentials()) {
        secrets.push_back(schwab->Credentials()->app_key);
        secrets.push_back(schwab->Credentials()->app_secret);
    }
    if (const auto* schwab = dynamic_cast<const SchwabConfiguration*>(&config);
        schwab && schwab->AccountNumber().size() >= 6) {
        // Kestrel masks it in its own lines, but a Schwab error body quoted
        // in a log line can carry it. Shorter would mask ordinary numbers.
        secrets.push_back(schwab->AccountNumber());
    }
    if (const auto* databento =
            dynamic_cast<const DatabentoConfiguration*>(&config);
        databento && databento->Credentials()) {
        secrets.push_back(databento->Credentials()->api_key);
    }
    if (const auto& alerts = config.GetAlerts(); alerts.credentials) {
        secrets.push_back(alerts.credentials->heartbeat_ping_key);
        // Each Alerter masks its own webhook; this masks the other one too,
        // with its <id>/<token> and its token alone, as the Alerter does.
        const auto& credentials = *alerts.credentials;
        for (const std::string& url : {credentials.discord_webhook_url,
                                       credentials.report_webhook_url}) {
            secrets.push_back(url);
            constexpr std::string_view kWebhooks = "/webhooks/";
            if (const auto at = url.find(kWebhooks); at != std::string::npos) {
                const std::string path = url.substr(at + kWebhooks.size());
                secrets.push_back(path);
                if (const auto slash = path.find('/');
                    slash != std::string::npos) {
                    secrets.push_back(path.substr(slash + 1));
                }
            }
        }
    }
    return secrets;
}

namespace {

// The shortest [recording] account_sync_interval_ms other than 0.
constexpr std::int64_t kMinAccountSyncMs = 60'000;

Result<std::string> ReadFile(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in) {
        return MakeError(ErrorCategory::kNotFound,
                         "cannot open " + path.string());
    }
    std::stringstream buf;
    buf << in.rdbuf();
    return buf.str();
}

}  // namespace

class ConfigParser {
   public:
    struct ParsedCommon {
        CommonSettings settings;
        std::optional<toml::table> secrets;
    };

    static Result<toml::table> ParseToml(std::string_view text,
                                         std::string_view what) {
        try {
            return toml::parse(text);
        } catch (const toml::parse_error& e) {
            return MakeError(ErrorCategory::kParse,
                             std::string("invalid TOML in ") +
                                 std::string(what) + ": " +
                                 std::string(e.description()));
        }
    }

    // A numeric TOML value -> Decimal, without letting a double near prices.
    // Integers and strings are exact; floats (used only for rates like 12.5) go
    // through their shortest round-trip text.
    static Result<Decimal> NumberNode(const toml::node& node,
                                      const std::string& name) {
        if (const auto i = node.value<std::int64_t>(); i && node.is_integer()) {
            return Decimal(*i, 0);
        }
        if (node.is_string()) {
            return Decimal::Parse(node.value<std::string>().value());
        }
        if (const auto f = node.as_floating_point()) {
            char buf[64];
            const auto [end, ec] =
                std::to_chars(buf, buf + sizeof buf, f->get());
            if (ec == std::errc()) {
                return Decimal::Parse(std::string_view(buf, end));
            }
        }
        return MakeError(ErrorCategory::kInvalidArgument,
                         name + " must be a number or a numeric string");
    }

    static Result<Decimal> Bps(const toml::table& t, const char* key,
                               const Decimal& fallback) {
        const auto* node = t.get(key);
        if (!node) {
            return fallback;
        }
        auto bps = NumberNode(*node, key);
        if (!bps) {
            return std::unexpected(bps.error());
        }
        if (bps->IsNegative()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             std::string(key) + " cannot be negative");
        }
        return *bps * Decimal(1, 4);
    }

    // [[paper.fee_changes]]: every key but `symbols` is required, and the
    // symbols must be ones the config trades, so a typo is not a fee that
    // quietly never applies.
    static Result<std::vector<trading::PaperFeeChange>> FeeChanges(
        const toml::table& paper, const std::vector<types::Symbol>& traded) {
        std::vector<trading::PaperFeeChange> out;
        const auto* node = paper.get("fee_changes");
        if (!node) {
            return out;
        }
        const auto bad = [](const std::string& what) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[[paper.fee_changes]] " + what);
        };
        const auto* entries = node->as_array();
        if (!entries || !std::ranges::all_of(*entries, [](const auto& e) {
                return e.is_table();
            })) {
            return bad("must be an array of tables");
        }
        for (const auto& element : *entries) {
            const auto& entry = *element.as_table();
            if (auto ok = RejectUnknownKeys(
                    &entry, "paper.fee_changes",
                    {"from", "maker_fee_bps", "taker_fee_bps", "symbols"});
                !ok) {
                return std::unexpected(ok.error());
            }
            trading::PaperFeeChange change;
            const auto from = entry["from"].value<std::string>();
            if (!from) {
                return bad(
                    "needs from, a time such as "
                    "\"2027-01-15T12:00:00Z\"");
            }
            auto time = types::ParseTimestamp(*from);
            if (!time) {
                return std::unexpected(time.error());
            }
            change.from = *time;
            if (!entry.contains("maker_fee_bps") ||
                !entry.contains("taker_fee_bps")) {
                return bad("needs maker_fee_bps and taker_fee_bps");
            }
            auto maker = Bps(entry, "maker_fee_bps", {});
            auto taker = Bps(entry, "taker_fee_bps", {});
            if (!maker) {
                return std::unexpected(maker.error());
            }
            if (!taker) {
                return std::unexpected(taker.error());
            }
            change.maker_fee_rate = *maker;
            change.taker_fee_rate = *taker;
            if (const auto* symbols_node = entry.get("symbols")) {
                const auto* symbols = symbols_node->as_array();
                if (!symbols || symbols->empty()) {
                    return bad("symbols must list at least one symbol");
                }
                for (const auto& s : *symbols) {
                    const auto text = s.value<std::string>();
                    if (!text) {
                        return bad("symbols must be strings");
                    }
                    auto symbol = types::NormalizeSymbol(*text);
                    if (!symbol) {
                        return std::unexpected(symbol.error());
                    }
                    if (std::ranges::find(traded, *symbol) == traded.end()) {
                        return bad("symbol '" + *symbol +
                                   "' is not in [general] symbols");
                    }
                    change.symbols.push_back(*symbol);
                }
            }
            for (const auto& other : out) {
                const bool same =
                    change.symbols.empty()
                        ? other.symbols.empty()
                        : std::ranges::any_of(
                              change.symbols, [&](const auto& symbol) {
                                  return std::ranges::find(other.symbols,
                                                           symbol) !=
                                         other.symbols.end();
                              });
                if (other.from == change.from && same) {
                    return bad("sets the same symbol's fees twice from " +
                               *from);
                }
            }
            out.push_back(std::move(change));
        }
        return out;
    }

    static Result<ParsedCommon> Common(const toml::table& root,
                                       Provider expected,
                                       const LoadOptions& options) {
        CommonSettings c;
        if (auto ok = RejectUnknownTables(root); !ok) {
            return std::unexpected(ok.error());
        }
        const auto* general = root["general"].as_table();
        if (!general) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "config is missing the [general] table");
        }
        if (auto ok = RejectUnknownKeys(
                general, "general",
                {"provider", "mode", "symbols", "secrets_file"});
            !ok) {
            return std::unexpected(ok.error());
        }

        if (const auto provider = general->get("provider")) {
            const auto name = provider->value<std::string>();
            if (!name || *name != ToString(expected)) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "[general] provider is '" +
                                     name.value_or("?") +
                                     "' but this loader expects '" +
                                     std::string(ToString(expected)) + "'");
            }
        }
        if (const auto mode = general->get("mode")) {
            const auto m = mode->value<std::string>();
            if (m == "paper") {
                c.mode = Mode::kPaper;
            } else if (m == "live") {
                c.mode = Mode::kLive;
            } else {
                return MakeError(
                    ErrorCategory::kInvalidArgument,
                    "[general] mode must be \"paper\" or \"live\"");
            }
        }

        if (root.contains("strategy") && root.contains("strategies")) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "[strategy] and [[strategies]] cannot both be set");
        }
        if (root.contains("strategy") && !root["strategy"].is_table()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[strategy] must be a table");
        }

        std::vector<types::Symbol> slot_symbol_union;
        std::set<types::Symbol> seen_union_symbols;
        std::map<std::string, std::set<types::Symbol>> slot_symbols_by_label;
        if (root.contains("strategies")) {
            const auto* entries = root["strategies"].as_array();
            if (!entries || entries->empty() ||
                !entries->is_array_of_tables() ||
                !std::ranges::all_of(
                    *entries, [](const auto& e) { return e.is_table(); })) {
                return MakeError(
                    ErrorCategory::kInvalidArgument,
                    "[[strategies]] must be a non-empty array of tables");
            }
            for (const auto& elem : *entries) {
                const auto& entry = *elem.as_table();
                const auto* strat_node = entry.get("strategy");
                const auto strat_name =
                    strat_node && strat_node->is_string()
                        ? strat_node->value<std::string>()
                        : std::nullopt;
                if (!strat_name || strat_name->empty()) {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        "[[strategies]] entry requires a non-empty 'strategy' "
                        "string");
                }
                std::string label = *strat_name;
                if (const auto* label_node = entry.get("label")) {
                    if (!label_node->is_string()) {
                        return MakeError(
                            ErrorCategory::kInvalidArgument,
                            "[[strategies]] label must be a string");
                    }
                    label = *label_node->value<std::string>();
                }
                if (!IsValidSlotLabel(label)) {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        "[[strategies]] label '" + label +
                            "' must be 1-64 characters of A-Z, a-z, 0-9, '_' "
                            "or '-' and not a reserved name");
                }
                if (slot_symbols_by_label.contains(label)) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "duplicate [[strategies]] label '" +
                                         label + "'");
                }

                const auto* sym_node = entry.get("symbol");
                const auto* syms_node = entry.get("symbols");
                if ((sym_node == nullptr) == (syms_node == nullptr)) {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        "[[strategies]] slot '" + label +
                            "' must set exactly one of 'symbol' or 'symbols'");
                }
                std::set<types::Symbol> slot_symbols;
                const auto add_slot_symbol =
                    [&](std::string_view raw_sym) -> Result<void> {
                    auto norm = types::NormalizeSymbol(raw_sym);
                    if (!norm) {
                        return std::unexpected(norm.error());
                    }
                    slot_symbols.insert(*norm);
                    if (seen_union_symbols.insert(*norm).second) {
                        slot_symbol_union.push_back(*norm);
                    }
                    return {};
                };
                if (sym_node) {
                    if (!sym_node->is_string()) {
                        return MakeError(ErrorCategory::kInvalidArgument,
                                         "[[strategies]] slot '" + label +
                                             "' symbol must be a string");
                    }
                    if (auto ok =
                            add_slot_symbol(*sym_node->value<std::string>());
                        !ok) {
                        return std::unexpected(ok.error());
                    }
                } else {
                    const auto* arr = syms_node->as_array();
                    if (!arr || arr->empty() ||
                        !std::ranges::all_of(*arr, [](const auto& e) {
                            return e.is_string();
                        })) {
                        return MakeError(
                            ErrorCategory::kInvalidArgument,
                            "[[strategies]] slot '" + label +
                                "' symbols must be a non-empty array of "
                                "strings");
                    }
                    for (const auto& item : *arr) {
                        const auto s = item.value<std::string>();
                        if (!s || s->empty() ||
                            s->find(',') != std::string::npos) {
                            return MakeError(
                                ErrorCategory::kInvalidArgument,
                                "[[strategies]] slot '" + label +
                                    "' symbols entries must be non-empty "
                                    "strings without commas");
                        }
                        if (auto ok = add_slot_symbol(*s); !ok) {
                            return std::unexpected(ok.error());
                        }
                    }
                }

                StrategySpec spec;
                spec.strategy = *strat_name;
                spec.label = label;
                for (const auto& [key, node] : entry) {
                    if (key.str() == "strategy" || key.str() == "label") {
                        continue;
                    }
                    auto text = ParamText(node, "[[strategies]] (" + label +
                                                    ") " + std::string(key));
                    if (!text) {
                        return std::unexpected(text.error());
                    }
                    spec.params[std::string(key.str())] = std::move(*text);
                }
                slot_symbols_by_label.emplace(label, std::move(slot_symbols));
                c.strategies.push_back(std::move(spec));
            }
        }

        if (const auto* symbols_node = general->get("symbols")) {
            const auto* symbols = symbols_node->as_array();
            if (!symbols || symbols->empty()) {
                return MakeError(
                    ErrorCategory::kInvalidArgument,
                    "[general] symbols must list at least one symbol");
            }
            for (const auto& s : *symbols) {
                const auto text = s.value<std::string>();
                if (!text) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "[general] symbols must be strings");
                }
                auto sym = types::NormalizeSymbol(*text);
                if (!sym) {
                    return std::unexpected(sym.error());
                }
                c.symbols.push_back(*sym);
            }
            if (!c.strategies.empty()) {
                for (const auto& sym : slot_symbol_union) {
                    if (std::find(c.symbols.begin(), c.symbols.end(), sym) ==
                        c.symbols.end()) {
                        return MakeError(
                            ErrorCategory::kInvalidArgument,
                            "[[strategies]] symbol '" + sym +
                                "' is not in [general] symbols");
                    }
                }
            }
        } else if (!c.strategies.empty()) {
            c.symbols = std::move(slot_symbol_union);
        } else {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[general] symbols must list at least one symbol");
        }

        auto secrets = Secrets(root, options);
        if (!secrets) {
            return std::unexpected(secrets.error());
        }

        if (const auto* database = root["database"].as_table()) {
            auto db = Database(*database, options, *secrets);
            if (!db) {
                return std::unexpected(db.error());
            }
            c.database = std::move(*db);
        }

        if (root.contains("risk") && !root["risk"].is_table()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[risk] must be a table");
        }
        if (const auto* risk = root["risk"].as_table()) {
            auto limits = Risk(*risk, "[risk]", true);
            if (!limits) {
                return std::unexpected(limits.error());
            }
            if (!c.strategies.empty()) {
                if (const auto* allowed =
                        risk->get_as<toml::array>("allowed_symbols")) {
                    if (allowed->empty()) {
                        return MakeError(
                            ErrorCategory::kInvalidArgument,
                            "[risk] allowed_symbols must not be empty");
                    }
                    for (const auto& sym : (*limits)->allowed_symbols) {
                        if (std::find(c.symbols.begin(), c.symbols.end(),
                                      sym) == c.symbols.end()) {
                            return MakeError(
                                ErrorCategory::kInvalidArgument,
                                "[risk] allowed_symbols symbol '" + sym +
                                    "' is not in [general] symbols");
                        }
                    }
                }
            }
            c.risk = std::move(*limits);
            for (const auto& [name, node] : *risk) {
                if (!node.is_table()) {
                    continue;
                }
                const std::string label(name.str());
                const std::string section = "[risk." + label + "]";
                const auto* subtable = node.as_table();
                if (!c.strategies.empty()) {
                    if (!slot_symbols_by_label.contains(label)) {
                        return MakeError(
                            ErrorCategory::kInvalidArgument,
                            section +
                                " does not match any [[strategies]] label");
                    }
                    for (const auto portfolio_key : kAccountOnlyRiskKeys) {
                        if (subtable->contains(portfolio_key)) {
                            return MakeError(
                                ErrorCategory::kInvalidArgument,
                                section + " cannot set account-only limit '" +
                                    std::string(portfolio_key) + "'");
                        }
                    }
                }
                auto overrides = Risk(*subtable, section, false);
                if (!overrides) {
                    return std::unexpected(overrides.error());
                }
                if (!c.strategies.empty()) {
                    if (const auto* allowed =
                            subtable->get_as<toml::array>("allowed_symbols")) {
                        if (allowed->empty()) {
                            return MakeError(
                                ErrorCategory::kInvalidArgument,
                                section + " allowed_symbols must not be empty");
                        }
                        const auto& slot_syms = slot_symbols_by_label.at(label);
                        for (const auto& sym : (*overrides)->allowed_symbols) {
                            if (!slot_syms.contains(sym)) {
                                std::string msg = section;
                                msg += " allowed_symbols symbol '";
                                msg += sym;
                                msg += "' is not in slot '";
                                msg += label;
                                msg += "' symbols";
                                return MakeError(
                                    ErrorCategory::kInvalidArgument,
                                    std::move(msg));
                            }
                        }
                    }
                }
                if (*overrides) {
                    c.strategy_risk[label] = std::move(**overrides);
                }
            }
        }

        if (const auto* strategy = root["strategy"].as_table()) {
            for (const auto& [key, node] : *strategy) {
                if (key.str() == "symbol" && !node.is_string()) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "[strategy] symbol must be a string");
                }
                auto text = ParamText(node, "[strategy] " + std::string(key));
                if (!text) {
                    return std::unexpected(text.error());
                }
                c.strategy[std::string(key.str())] = std::move(*text);
            }
        }

        if (const auto* recording = root["recording"].as_table()) {
            for (const auto& [key, node] : *recording) {
                if (key.str() == "enabled") {
                    const auto v = node.value<bool>();
                    if (!v || !node.is_boolean()) {
                        return MakeError(ErrorCategory::kInvalidArgument,
                                         "[recording] enabled must be true or "
                                         "false");
                    }
                    c.recording.enabled = *v;
                } else if (key.str() == "pnl_interval_ms") {
                    const auto v = node.is_integer()
                                       ? node.value<std::int64_t>()
                                       : std::nullopt;
                    if (!v || *v < 0) {
                        return MakeError(ErrorCategory::kInvalidArgument,
                                         "[recording] pnl_interval_ms must be "
                                         "a whole number of milliseconds");
                    }
                    c.recording.pnl_interval = std::chrono::milliseconds(*v);
                } else if (key.str() == "latency") {
                    const auto v = node.value<bool>();
                    if (!v || !node.is_boolean()) {
                        return MakeError(ErrorCategory::kInvalidArgument,
                                         "[recording] latency must be true or "
                                         "false");
                    }
                    c.recording.latency = *v;
                } else if (key.str() == "latency_interval_ms") {
                    const auto v = node.is_integer()
                                       ? node.value<std::int64_t>()
                                       : std::nullopt;
                    if (!v || *v < 1) {
                        return MakeError(ErrorCategory::kInvalidArgument,
                                         "[recording] latency_interval_ms must "
                                         "be a whole number of milliseconds, "
                                         "at least 1");
                    }
                    c.recording.latency_interval =
                        std::chrono::milliseconds(*v);
                } else if (key.str() == "account_sync_interval_ms") {
                    // Each sync reads the account's trade history, which
                    // draws on the venue's rate limits (Kraken's
                    // TradesHistory costs 2 of a counter that decays at
                    // 0.33/s), so no more than once a minute.
                    const auto v = node.is_integer()
                                       ? node.value<std::int64_t>()
                                       : std::nullopt;
                    if (!v || (*v != 0 && *v < kMinAccountSyncMs)) {
                        return MakeError(
                            ErrorCategory::kInvalidArgument,
                            "[recording] account_sync_interval_ms must be 0 "
                            "(never) or a whole number of milliseconds, at "
                            "least 60000");
                    }
                    c.recording.account_sync_interval =
                        std::chrono::milliseconds(*v);
                } else {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "[recording] has an unknown key '" +
                                         std::string(key.str()) + "'");
                }
            }
        }

        if (const auto* http = root["http"].as_table()) {
            for (const auto& [key, node] : *http) {
                if (key.str() == "slow_request_ms") {
                    const auto v = node.is_integer()
                                       ? node.value<std::int64_t>()
                                       : std::nullopt;
                    if (!v || *v < 1) {
                        return MakeError(ErrorCategory::kInvalidArgument,
                                         "[http] slow_request_ms must be a "
                                         "whole number of milliseconds, at "
                                         "least 1");
                    }
                    c.http.slow_request = std::chrono::milliseconds(*v);
                } else {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "[http] has an unknown key '" +
                                         std::string(key.str()) + "'");
                }
            }
        }

        auto alerts = Alerts(root, options, *secrets);
        if (!alerts) {
            return std::unexpected(alerts.error());
        }
        c.alerts = std::move(*alerts);

        if (const auto* paper = root["paper"].as_table()) {
            if (auto ok = RejectUnknownKeys(
                    paper, "paper",
                    {"initial_balances", "maker_fee_bps", "taker_fee_bps",
                     "slippage_bps", "default_quote_asset",
                     "cap_limit_fills_at_quote_size", "order_latency_ms",
                     "report_latency_ms", "limit_fill_model", "allow_short",
                     "short_margin", "short_maintenance_margin",
                     "short_borrow_bps", "fee_changes", "account"});
                !ok) {
                return std::unexpected(ok.error());
            }
            if (const auto* account = paper->get("account")) {
                const auto name = account->value_exact<std::string>();
                if (!name || name->empty()) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "[paper] account must be a name");
                }
                c.paper_account = *name;
            }
            auto& p = c.paper;
            if (const auto* balances =
                    paper->get_as<toml::table>("initial_balances")) {
                p.initial_balances.clear();
                for (const auto& [asset, node] : *balances) {
                    auto amount = NumberNode(
                        node, "initial_balances." + std::string(asset.str()));
                    if (!amount) {
                        return std::unexpected(amount.error());
                    }
                    if (amount->IsNegative()) {
                        return MakeError(ErrorCategory::kInvalidArgument,
                                         "initial balance cannot be negative");
                    }
                    p.initial_balances[std::string(asset.str())] = *amount;
                }
            }
            auto maker = Bps(*paper, "maker_fee_bps", p.maker_fee_rate);
            auto taker = Bps(*paper, "taker_fee_bps", p.taker_fee_rate);
            auto slip = Bps(*paper, "slippage_bps", p.slippage);
            if (!maker) {
                return std::unexpected(maker.error());
            }
            if (!taker) {
                return std::unexpected(taker.error());
            }
            if (!slip) {
                return std::unexpected(slip.error());
            }
            p.maker_fee_rate = *maker;
            p.taker_fee_rate = *taker;
            p.slippage = *slip;
            auto changes = FeeChanges(*paper, c.symbols);
            if (!changes) {
                return std::unexpected(changes.error());
            }
            p.fee_changes = std::move(*changes);
            if (const auto v = paper->get("default_quote_asset")) {
                if (!v->is_string()) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "[paper] default_quote_asset must be a "
                                     "string");
                }
                p.default_quote_asset = v->value_or(p.default_quote_asset);
            }
            if (const auto v = paper->get("cap_limit_fills_at_quote_size")) {
                if (!v->is_boolean()) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "[paper] cap_limit_fills_at_quote_size "
                                     "must be true or false");
                }
                p.cap_limit_fills_at_quote_size = v->value_or(false);
            }
            if (const auto v = paper->get("allow_short")) {
                if (!v->is_boolean()) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "[paper] allow_short must be true or "
                                     "false");
                }
                p.allow_short = v->value_or(false);
            }
            if (const auto* node = paper->get("short_margin")) {
                auto margin = NumberNode(*node, "short_margin");
                if (!margin) {
                    return std::unexpected(margin.error());
                }
                if (*margin < Decimal::FromInt(1)) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "[paper] short_margin must be at least 1 "
                                     "(the short's own proceeds)");
                }
                p.short_margin = *margin;
            }
            if (const auto* node = paper->get("short_maintenance_margin")) {
                auto maint = NumberNode(*node, "short_maintenance_margin");
                if (!maint) {
                    return std::unexpected(maint.error());
                }
                if (*maint < Decimal::FromInt(1)) {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        "[paper] short_maintenance_margin must be at least 1 "
                        "(the short's own value)");
                }
                p.short_maintenance_margin = *maint;
            }
            if (p.short_maintenance_margin > p.short_margin) {
                return MakeError(
                    ErrorCategory::kInvalidArgument,
                    "[paper] short_maintenance_margin cannot exceed "
                    "short_margin");
            }
            auto borrow = Bps(*paper, "short_borrow_bps", p.short_borrow_rate);
            if (!borrow) {
                return std::unexpected(borrow.error());
            }
            p.short_borrow_rate = *borrow;
            for (const auto& [key, latency] :
                 {std::pair{"order_latency_ms", &p.order_latency},
                  std::pair{"report_latency_ms", &p.report_latency}}) {
                const auto* node = paper->get(key);
                if (!node) {
                    continue;
                }
                const auto v = node->is_integer() ? node->value<std::int64_t>()
                                                  : std::nullopt;
                if (!v || *v < 0) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     std::string("[paper] ") + key +
                                         " must be a whole number of "
                                         "milliseconds");
                }
                *latency = std::chrono::milliseconds(*v);
            }
            if (const auto v = paper->get("limit_fill_model")) {
                const auto name = v->value<std::string>();
                if (name == "cross") {
                    p.limit_fill_model = trading::LimitFillModel::kCross;
                } else if (name == "conservative") {
                    p.limit_fill_model = trading::LimitFillModel::kConservative;
                } else {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        "[paper] limit_fill_model must be \"cross\" or "
                        "\"conservative\"");
                }
            }
        }
        return ParsedCommon{std::move(c), std::move(*secrets)};
    }

    // A scalar TOML value as the text a strategy parses; an array of non-empty
    // comma-free strings or whole numbers as them joined with commas.
    static Result<std::string> ParamText(const toml::node& node,
                                         const std::string& name) {
        if (const auto* array = node.as_array()) {
            if (array->empty()) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 name + " must not be empty");
            }
            if (std::ranges::all_of(
                    *array, [](const auto& e) { return e.is_string(); })) {
                std::string text;
                for (const auto& element : *array) {
                    const auto s = element.value<std::string>();
                    if (!s || s->empty() ||
                        s->find(',') != std::string::npos) {
                        return MakeError(
                            ErrorCategory::kInvalidArgument,
                            name +
                                " strings must be non-empty and contain no "
                                "commas");
                    }
                    text += (text.empty() ? "" : ",") + *s;
                }
                return text;
            }
            std::string text;
            for (const auto& element : *array) {
                const auto v = element.is_integer()
                                   ? element.value<std::int64_t>()
                                   : std::nullopt;
                if (!v || *v < 0) {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        name + " must be an array of whole numbers");
                }
                text += (text.empty() ? "" : ",") + std::to_string(*v);
            }
            return text;
        }
        if (const auto s = node.value<std::string>()) {
            return *s;
        }
        if (const auto b = node.value<bool>(); b && node.is_boolean()) {
            return std::string(*b ? "true" : "false");
        }
        if (node.is_integer() || node.is_floating_point()) {
            auto d = NumberNode(node, name);
            if (!d) {
                return std::unexpected(d.error());
            }
            return d->ToString();
        }
        return MakeError(
            ErrorCategory::kInvalidArgument,
            name +
                " must be a string, a number, a boolean or an array of "
                "strings or whole numbers");
    }

    static Result<std::optional<Decimal>> RiskAmount(const toml::table& t,
                                                     const std::string& where,
                                                     const char* key) {
        const auto* node = t.get(key);
        if (!node) {
            return std::optional<Decimal>{};
        }
        auto amount = NumberNode(*node, where + " " + key);
        if (!amount) {
            return std::unexpected(amount.error());
        }
        if (amount->Sign() <= 0) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             where + " " + key + " must be positive");
        }
        return std::optional<Decimal>(*amount);
    }

    static Result<std::optional<std::size_t>> RiskCount(
        const toml::table& t, const std::string& where, const char* key) {
        const auto* node = t.get(key);
        if (!node) {
            return std::optional<std::size_t>{};
        }
        const auto n =
            node->is_integer() ? node->value<std::int64_t>() : std::nullopt;
        if (!n || *n < 1) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             where + " " + key + " must be a positive integer");
        }
        return std::optional<std::size_t>(static_cast<std::size_t>(*n));
    }

    static constexpr std::string_view kRiskKeys[] = {
        "max_order_notional",     "max_position_notional",
        "max_open_orders",        "max_orders_per_minute",
        "max_daily_loss",         "allowed_symbols",
        "max_price_age_ms",       "max_orders_per_day",
        "max_consecutive_losses", "max_drawdown",
        "max_drawdown_close",     "max_loss_per_position",
        "max_total_notional",     "max_symbol_share",
        "max_quote_age_ms"};

    static constexpr std::string_view kAccountOnlyRiskKeys[] = {
        "max_total_notional", "max_symbol_share", "max_daily_loss",
        "max_drawdown", "max_drawdown_close"};

    static bool IsRiskScalarKey(std::string_view key) {
        return std::find(std::begin(kRiskKeys), std::end(kRiskKeys), key) !=
               std::end(kRiskKeys);
    }

    static bool IsValidSlotLabel(std::string_view label) {
        if (label.empty() || label.size() > 64 || label == "slot" ||
            IsRiskScalarKey(label)) {
            return false;
        }
        return std::ranges::all_of(label, [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == '_' || c == '-';
        });
    }

    // Unknown keys are errors: a misspelled limit would otherwise be silently
    // unset, which is the wrong way for a safety setting to fail. In the
    // global table, sub-tables are the per-strategy sections, read separately.
    static Result<std::optional<trading::RiskLimits>> Risk(
        const toml::table& section, const std::string& where,
        bool allow_tables) {
        for (const auto& [key, node] : section) {
            if (allow_tables && node.is_table()) {
                continue;
            }
            if (!IsRiskScalarKey(key.str())) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 where + " has an unknown key '" +
                                     std::string(key.str()) + "'");
            }
        }
        trading::RiskLimits limits;
        auto order = RiskAmount(section, where, "max_order_notional");
        auto position = RiskAmount(section, where, "max_position_notional");
        auto loss = RiskAmount(section, where, "max_daily_loss");
        auto open = RiskCount(section, where, "max_open_orders");
        auto rate = RiskCount(section, where, "max_orders_per_minute");
        auto age = RiskCount(section, where, "max_price_age_ms");
        auto per_day = RiskCount(section, where, "max_orders_per_day");
        auto streak = RiskCount(section, where, "max_consecutive_losses");
        auto drawdown = RiskAmount(section, where, "max_drawdown");
        auto drawdown_close = RiskAmount(section, where, "max_drawdown_close");
        auto position_loss =
            RiskAmount(section, where, "max_loss_per_position");
        auto total = RiskAmount(section, where, "max_total_notional");
        auto share = RiskAmount(section, where, "max_symbol_share");
        auto quote_age = RiskCount(section, where, "max_quote_age_ms");
        if (!order) return std::unexpected(order.error());
        if (!position) return std::unexpected(position.error());
        if (!loss) return std::unexpected(loss.error());
        if (!open) return std::unexpected(open.error());
        if (!rate) return std::unexpected(rate.error());
        if (!age) return std::unexpected(age.error());
        if (!per_day) return std::unexpected(per_day.error());
        if (!streak) return std::unexpected(streak.error());
        if (!drawdown) return std::unexpected(drawdown.error());
        if (!drawdown_close) return std::unexpected(drawdown_close.error());
        if (!position_loss) return std::unexpected(position_loss.error());
        if (!total) return std::unexpected(total.error());
        if (!share) return std::unexpected(share.error());
        if (!quote_age) return std::unexpected(quote_age.error());
        if (*share && **share > Decimal(1, 0)) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             where + " max_symbol_share must be at most 1");
        }
        limits.max_order_notional = *order;
        limits.max_position_notional = *position;
        limits.max_daily_loss = *loss;
        limits.max_open_orders = *open;
        limits.max_orders_per_minute = *rate;
        limits.max_orders_per_day = *per_day;
        limits.max_consecutive_losses = *streak;
        limits.max_drawdown = *drawdown;
        limits.max_drawdown_close = *drawdown_close;
        limits.max_loss_per_position = *position_loss;
        limits.max_total_notional = *total;
        limits.max_symbol_share = *share;
        if (*quote_age) {
            limits.max_quote_age = std::chrono::milliseconds(**quote_age);
        }
        if (*age) {
            limits.max_price_age = std::chrono::milliseconds(**age);
        }
        if (const auto* node = section.get("allowed_symbols")) {
            const auto* list = node->as_array();
            if (!list) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 where + " allowed_symbols must be an array");
            }
            for (const auto& item : *list) {
                const auto text = item.value<std::string>();
                if (!text) {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        where + " allowed_symbols must be strings");
                }
                auto sym = types::NormalizeSymbol(*text);
                if (!sym) {
                    return std::unexpected(sym.error());
                }
                limits.allowed_symbols.insert(*sym);
            }
        }
        const bool any =
            limits.max_order_notional || limits.max_position_notional ||
            limits.max_open_orders || limits.max_orders_per_minute ||
            limits.max_daily_loss || limits.max_price_age ||
            limits.max_orders_per_day || limits.max_consecutive_losses ||
            limits.max_drawdown || limits.max_drawdown_close ||
            limits.max_loss_per_position || limits.max_total_notional ||
            limits.max_symbol_share || limits.max_quote_age ||
            !limits.allowed_symbols.empty();
        if (!any) {
            return std::optional<trading::RiskLimits>{};
        }
        return std::optional<trading::RiskLimits>(std::move(limits));
    }

    static Result<db::ConnectionOptions> Database(
        const toml::table& section, const LoadOptions& o,
        const std::optional<toml::table>& secrets) {
        if (auto ok = RejectSecrets(&section, "database"); !ok) {
            return std::unexpected(ok.error());
        }
        if (auto ok =
                RejectUnknownKeys(&section, "database",
                                  {"host", "port", "dbname", "user", "sslmode",
                                   "statement_timeout_ms", "disk_path"});
            !ok) {
            return std::unexpected(ok.error());
        }
        db::ConnectionOptions d;
        for (const auto& [key, target] :
             {std::pair{"host", &d.host}, std::pair{"dbname", &d.dbname},
              std::pair{"user", &d.user}, std::pair{"sslmode", &d.sslmode}}) {
            auto s = Str(&section, "database", key, *target);
            if (!s) {
                return std::unexpected(s.error());
            }
            *target = std::move(*s);
        }
        if (const auto* node = section.get("port")) {
            const auto port =
                node->is_integer() ? node->value<std::int64_t>() : std::nullopt;
            if (!port || *port < 1 || *port > 65535) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "[database] port must be 1-65535");
            }
            d.port = static_cast<int>(*port);
        }
        if (const auto* node = section.get("statement_timeout_ms")) {
            const auto ms = node->value<std::int64_t>();
            if (!node->is_integer() || !ms || *ms < 0) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "[database] statement_timeout_ms must be a "
                                 "whole number of milliseconds, 0 (no limit) "
                                 "or more");
            }
            d.statement_timeout = std::chrono::milliseconds(*ms);
        }
        if (section.contains("disk_path")) {
            auto path = Str(&section, "database", "disk_path", "");
            if (!path) {
                return std::unexpected(path.error());
            }
            d.disk_path = std::move(*path);
        } else if (d.host.empty() || d.host.starts_with('/') ||
                   d.host == "localhost" || d.host == "127.0.0.1" ||
                   d.host == "::1") {
            // On this machine: most likely on the root disk.
            d.disk_path = "/";
        }
        d.password = Secret(o, secrets, "database", "password",
                            "KESTREL_DATABASE_PASSWORD")
                         .value_or("");
        return d;
    }

    static bool IsHeartbeatSlug(std::string_view slug) {
        return !slug.empty() && slug.size() <= 100 &&
               std::ranges::all_of(slug, [](char c) {
                   return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                          c == '_' || c == '-';
               });
    }

    static bool IsHeartbeatPingKey(std::string_view key) {
        return !key.empty() && key.size() <= 128 &&
               std::ranges::all_of(key, [](char c) {
                   return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '_' || c == '-';
               });
    }

    // https:// only (no loopback http), checked as net::IsHttpsOrLoopbackUrl
    // checks the heartbeat URL, without its trailing '/'.
    static std::optional<std::string> NormalizeHeartbeatBaseUrl(
        std::string_view raw) {
        if (!raw.starts_with("https://") ||
            !net::IsHttpsOrLoopbackUrl(raw, false)) {
            return std::nullopt;
        }
        if (raw.ends_with('/')) {
            raw.remove_suffix(1);
        }
        return std::string(raw);
    }

    // The [alerts] table, with the webhook and ping key from the environment
    // or the secrets file. Secrets are checked for form and never echoed.
    static Result<AlertSettings> Alerts(
        const toml::table& root, const LoadOptions& o,
        const std::optional<toml::table>& secrets) {
        AlertSettings a;
        a.name = o.config_name;
        if (root.contains("alerts") && !root["alerts"].is_table()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[alerts] must be a table");
        }
        const auto* section = root["alerts"].as_table();
        if (auto ok = RejectSecrets(section, "alerts"); !ok) {
            return std::unexpected(ok.error());
        }
        if (section) {
            for (const char* key :
                 {"discord_webhook_url", "webhook_url", "heartbeat_url",
                  "heartbeat_ping_key", "ping_key", "report_webhook_url"}) {
                if (section->contains(key)) {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        std::string("[alerts] contains '") + key +
                            "': alert credentials must come from the "
                            "environment or the secrets file, never the main "
                            "config");
                }
            }
        }
        if (auto ok = RejectUnknownKeys(
                section, "alerts",
                {"enabled", "lifecycle", "name", "heartbeat_slug",
                 "heartbeat_interval_ms", "heartbeat_base_url"});
            !ok) {
            return std::unexpected(ok.error());
        }
        if (section) {
            for (const auto& [key, target] :
                 {std::pair{"enabled", &a.enabled},
                  std::pair{"lifecycle", &a.lifecycle}}) {
                if (const auto* node = section->get(key)) {
                    if (!node->is_boolean()) {
                        return MakeError(ErrorCategory::kInvalidArgument,
                                         std::string("[alerts] ") + key +
                                             " must be true or false");
                    }
                    *target = node->value_or(*target);
                }
            }
            if (const auto* node = section->get("name")) {
                const auto name = node->value<std::string>();
                if (!node->is_string() || !name || name->empty() ||
                    name->size() > 100 ||
                    std::ranges::any_of(*name, [](unsigned char c) {
                        return c < 0x20 || c == 0x7f;
                    })) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "[alerts] name must be a string of 1-100 "
                                     "bytes, one line");
                }
                a.name = *name;
            }
            if (const auto* node = section->get("heartbeat_slug")) {
                const auto slug = node->value<std::string>();
                if (!node->is_string() || !slug || !IsHeartbeatSlug(*slug)) {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        "[alerts] heartbeat_slug must be 1-100 characters of "
                        "a-z, 0-9, '_' or '-'");
                }
                a.heartbeat_slug = *slug;
            }
            if (const auto* node = section->get("heartbeat_interval_ms")) {
                const auto ms = node->is_integer() ? node->value<std::int64_t>()
                                                   : std::nullopt;
                if (!ms || *ms < 5'000 || *ms > 3'600'000) {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        "[alerts] heartbeat_interval_ms must be a whole number "
                        "of milliseconds between 5000 and 3600000");
                }
                a.heartbeat_interval = std::chrono::milliseconds(*ms);
            }
            if (const auto* node = section->get("heartbeat_base_url")) {
                const auto raw = node->value<std::string>();
                const auto normalized =
                    node->is_string() && raw
                        ? NormalizeHeartbeatBaseUrl(*raw)
                        : std::nullopt;
                if (!normalized) {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        "[alerts] heartbeat_base_url must be an https:// URL "
                        "with a host and no credentials, query or fragment");
                }
                a.heartbeat_base_url = *normalized;
            }
        }
        if (secrets) {
            // A misspelt key would leave alerts silently off.
            const auto node = (*secrets)["alerts"];
            if (node && !node.is_table()) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "the secrets file's [alerts] must be a table");
            }
            if (const auto* table = node.as_table()) {
                for (const auto& [key, value] : *table) {
                    if (key.str() != "discord_webhook_url" &&
                        key.str() != "heartbeat_ping_key" &&
                        key.str() != "report_webhook_url") {
                        return MakeError(ErrorCategory::kInvalidArgument,
                                         "the secrets file's [alerts] has an "
                                         "unknown key '" +
                                             std::string(key.str()) + "'");
                    }
                    if (!value.is_string()) {
                        return MakeError(ErrorCategory::kInvalidArgument,
                                         "the secrets file's [alerts] " +
                                             std::string(key.str()) +
                                             " must be a string");
                    }
                }
            }
        }
        const auto url = Secret(o, secrets, "alerts", "discord_webhook_url",
                                "KESTREL_ALERTS_DISCORD_WEBHOOK_URL");
        if (url && !net::IsDiscordWebhookUrl(*url)) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "the alerts discord_webhook_url is not a Discord webhook "
                "URL (https://discord.com/api/webhooks/<id>/<token>)");
        }
        const auto ping_key =
            Secret(o, secrets, "alerts", "heartbeat_ping_key",
                   "KESTREL_ALERTS_HEARTBEAT_PING_KEY");
        if (ping_key && !IsHeartbeatPingKey(*ping_key)) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "the alerts heartbeat_ping_key must be 1-128 characters of "
                "A-Z, a-z, 0-9, '_' or '-'");
        }
        const auto report_url =
            Secret(o, secrets, "alerts", "report_webhook_url",
                   "KESTREL_ALERTS_REPORT_WEBHOOK_URL");
        if (report_url && !net::IsDiscordWebhookUrl(*report_url)) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "the alerts report_webhook_url is not a Discord webhook "
                "URL (https://discord.com/api/webhooks/<id>/<token>)");
        }
        if (url || ping_key || report_url) {
            a.credentials =
                AlertCredentials{url.value_or(""), ping_key.value_or(""),
                                 report_url.value_or("")};
        }
        if (section && a.enabled) {
            // `lifecycle` applies only to `discord_webhook_url`; `name` heads
            // both Discord alerts and the daily report (`report_webhook_url`).
            const bool lifecycle_only = section->contains("lifecycle");
            const bool named = section->contains("name");
            const bool heartbeat_tuning =
                section->contains("heartbeat_interval_ms") ||
                section->contains("heartbeat_base_url");
            const bool heartbeat_any =
                a.heartbeat_slug.has_value() || heartbeat_tuning;
            if (a.heartbeat_slug && !ping_key) {
                spdlog::warn(
                    "[alerts] heartbeat_slug is set but no heartbeat_ping_key "
                    "was found (the secrets file's [alerts], or "
                    "KESTREL_ALERTS_HEARTBEAT_PING_KEY): heartbeat is off");
            } else if (!a.heartbeat_slug && heartbeat_tuning) {
                spdlog::warn(
                    "[alerts] sets heartbeat options without heartbeat_slug: "
                    "heartbeat is off");
            }
            const bool needs_discord =
                lifecycle_only || (named && !report_url) ||
                (!heartbeat_any && !report_url);
            if (!url && needs_discord) {
                spdlog::warn(
                    "[alerts] is set but no discord_webhook_url was found (the "
                    "secrets file's [alerts], or "
                    "KESTREL_ALERTS_DISCORD_WEBHOOK_URL): Discord alerts are "
                    "off");
            }
        }
        return a;
    }

    // A misspelled key would otherwise be silently ignored and its default
    // used, which for a config that can trade real money is the wrong way to
    // fail. Every section is checked; [risk] and [recording] check their own.
    static Result<void> RejectUnknownKeys(
        const toml::table* table, std::string_view section,
        std::initializer_list<std::string_view> known) {
        if (!table) {
            return {};
        }
        for (const auto& [key, node] : *table) {
            if (std::find(known.begin(), known.end(), key.str()) ==
                known.end()) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "[" + std::string(section) +
                                     "] has an unknown key '" +
                                     std::string(key.str()) + "'");
            }
        }
        return {};
    }

    // The tables a config may have (every provider's, whichever this is).
    static Result<void> RejectUnknownTables(const toml::table& root) {
        static constexpr std::string_view kTables[] = {
            "general",    "database",  "risk",      "strategy",
            "strategies", "recording", "http",      "alerts",
            "paper",      "kraken",    "binanceus", "schwab",
            "databento",  "ibkr"};
        for (const auto& [key, node] : root) {
            if (std::find(std::begin(kTables), std::end(kTables), key.str()) ==
                std::end(kTables)) {
                return MakeError(
                    ErrorCategory::kInvalidArgument,
                    "config has an unknown " +
                        std::string(node.is_table() ? "table [" : "key '") +
                        std::string(key.str()) + (node.is_table() ? "]" : "'"));
            }
        }
        return {};
    }

    // Credentials in the main file would end up in version control and logs.
    static Result<void> RejectSecrets(const toml::table* provider_table,
                                      std::string_view section) {
        if (!provider_table) {
            return {};
        }
        for (const char* key :
             {"api_key", "api_secret", "app_key", "app_secret", "secret",
              "password", "token", "access_token", "refresh_token"}) {
            if (provider_table->contains(key)) {
                return MakeError(
                    ErrorCategory::kInvalidArgument,
                    "[" + std::string(section) + "] contains '" + key +
                        "': credentials must come from environment variables "
                        "or the secrets file, "
                        "never the main config");
            }
        }
        return {};
    }

    static LoadOptions WithDefaults(LoadOptions o) {
        if (!o.getenv) {
            o.getenv =
                [](const std::string& name) -> std::optional<std::string> {
                const char* v = std::getenv(name.c_str());
                if (v && *v) {
                    return std::string(v);
                }
                return std::nullopt;
            };
        }
        if (o.base_dir.empty()) {
            o.base_dir = ".";
        }
        return o;
    }

    // The secrets file: KESTREL_SECRETS_FILE, else [general] secrets_file, else
    // <base_dir>/secrets.toml if present.
    static Result<std::optional<toml::table>> Secrets(const toml::table& root,
                                                      const LoadOptions& o) {
        std::filesystem::path path;
        bool explicit_path = false;
        if (const auto* general = root["general"].as_table()) {
            if (const auto* node = general->get("secrets_file")) {
                const auto s = node->value<std::string>();
                if (!node->is_string() || !s || s->empty()) {
                    return MakeError(
                        ErrorCategory::kInvalidArgument,
                        "[general] secrets_file must be a non-empty string");
                }
            }
        }
        if (const auto env = o.getenv("KESTREL_SECRETS_FILE")) {
            path = *env;
            explicit_path = true;
        } else if (const auto configured =
                       root["general"]["secrets_file"].value<std::string>()) {
            path = *configured;
            explicit_path = true;
        } else {
            path = "secrets.toml";
        }
        if (path.is_relative()) {
            path = o.base_dir / path;
        }
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) {
            if (explicit_path) {
                return MakeError(
                    ErrorCategory::kNotFound,
                    "secrets file " + path.string() + " does not exist");
            }
            return std::optional<toml::table>{};
        }
        struct stat st{};
        if (::stat(path.c_str(), &st) == 0 &&
            (st.st_mode & (S_IRWXG | S_IRWXO))) {
            spdlog::warn(
                "secrets file {} is accessible to other users; run: chmod 600 "
                "{}",
                path.string(), path.string());
        }
        auto text = ReadFile(path);
        if (!text) {
            return std::unexpected(text.error());
        }
        auto table = ParseToml(*text, path.string());
        if (!table) {
            return std::unexpected(table.error());
        }
        return std::optional<toml::table>(std::move(*table));
    }

    // Environment variable first, then the secrets file.
    static std::optional<std::string> Secret(
        const LoadOptions& o, const std::optional<toml::table>& secrets,
        const char* section, const char* field, const std::string& env_name) {
        if (const auto env = o.getenv(env_name)) {
            return env;
        }
        if (secrets) {
            if (const auto v = (*secrets)[section][field].value<std::string>();
                v && !v->empty()) {
                return v;
            }
        }
        return std::nullopt;
    }

    template <typename Cred, typename Make>
    static Result<std::optional<Cred>> Credentials(
        const LoadOptions& o, const std::optional<toml::table>& secrets,
        const char* section, const char* upper, const char* f1, const char* f2,
        Make make) {
        const auto a =
            Secret(o, secrets, section, f1,
                   std::string("KESTREL_") + upper + "_" + ToUpper(f1));
        const auto b =
            Secret(o, secrets, section, f2,
                   std::string("KESTREL_") + upper + "_" + ToUpper(f2));
        if (a && b) {
            return std::optional<Cred>(make(*a, *b));
        }
        if (a || b) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             std::string("incomplete ") + section +
                                 " credentials: need both " + f1 + " and " +
                                 f2);
        }
        return std::optional<Cred>{};
    }

    static std::string ToUpper(std::string s) {
        for (auto& c : s)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return s;
    }

    static Result<std::string> Str(const toml::table* t, const char* section,
                                   const char* key, std::string fallback) {
        if (t) {
            if (const auto* v = t->get(key)) {
                if (!v->is_string()) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     std::string("[") + section + "] " + key +
                                         " must be a string");
                }
                return v->value_or(fallback);
            }
        }
        return fallback;
    }

    // An integer key in [lo, hi], or `fallback` when absent.
    static Result<int> IntIn(const toml::table* t, const char* section,
                             const char* key, int fallback, int lo, int hi) {
        const auto* v = t ? t->get(key) : nullptr;
        if (!v) {
            return fallback;
        }
        const auto i = v->value<std::int64_t>();
        if (!v->is_integer() || !i || *i < lo || *i > hi) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             std::string("[") + section + "] " + key +
                                 " must be an integer from " +
                                 std::to_string(lo) + " to " +
                                 std::to_string(hi));
        }
        return static_cast<int>(*i);
    }

    static LoadOptions ForFile(const std::filesystem::path& path) {
        LoadOptions o;
        o.base_dir = path.has_parent_path() ? path.parent_path()
                                            : std::filesystem::path(".");
        o.config_name = path.stem().string();
        return o;
    }
};

std::optional<trading::RiskLimits> Configuration::GetRiskLimits(
    const std::string& strategy) const {
    const auto it = mCommon.strategy_risk.find(strategy);
    if (it == mCommon.strategy_risk.end()) {
        return mCommon.risk;
    }
    if (!mCommon.risk) {
        return it->second;
    }
    trading::RiskLimits merged = *mCommon.risk;
    const trading::RiskLimits& o = it->second;
    auto take = [](auto& into, const auto& from) {
        if (from) {
            into = from;
        }
    };
    take(merged.max_order_notional, o.max_order_notional);
    take(merged.max_position_notional, o.max_position_notional);
    take(merged.max_open_orders, o.max_open_orders);
    take(merged.max_orders_per_minute, o.max_orders_per_minute);
    take(merged.max_daily_loss, o.max_daily_loss);
    take(merged.max_price_age, o.max_price_age);
    take(merged.max_orders_per_day, o.max_orders_per_day);
    take(merged.max_consecutive_losses, o.max_consecutive_losses);
    take(merged.max_drawdown, o.max_drawdown);
    take(merged.max_drawdown_close, o.max_drawdown_close);
    take(merged.max_loss_per_position, o.max_loss_per_position);
    take(merged.max_total_notional, o.max_total_notional);
    take(merged.max_symbol_share, o.max_symbol_share);
    take(merged.max_quote_age, o.max_quote_age);
    if (!o.allowed_symbols.empty()) {
        merged.allowed_symbols = o.allowed_symbols;
    }
    return merged;
}

Result<KrakenConfiguration> KrakenConfiguration::Parse(std::string_view text,
                                                       const LoadOptions& raw) {
    const auto options = ConfigParser::WithDefaults(raw);
    auto root = ConfigParser::ParseToml(text, "config");
    if (!root) {
        return std::unexpected(root.error());
    }
    auto common = ConfigParser::Common(*root, Provider::kKraken, options);
    if (!common) {
        return std::unexpected(common.error());
    }
    const auto* section = (*root)["kraken"].as_table();
    if (auto ok = ConfigParser::RejectSecrets(section, "kraken"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = ConfigParser::RejectUnknownKeys(
            section, "kraken",
            {"rest_url", "ws_url", "ws_auth_url", "live_trading"});
        !ok) {
        return std::unexpected(ok.error());
    }
    auto creds = ConfigParser::Credentials<KrakenCredentials>(
        options, common->secrets, "kraken", "KRAKEN", "api_key", "api_secret",
        [](std::string k, std::string s) {
            return KrakenCredentials{std::move(k), std::move(s)};
        });
    if (!creds) {
        return std::unexpected(creds.error());
    }
    auto rest_url = ConfigParser::Str(section, "kraken", "rest_url",
                                      "https://api.kraken.com");
    if (!rest_url) {
        return std::unexpected(rest_url.error());
    }
    auto ws_url = ConfigParser::Str(section, "kraken", "ws_url",
                                    "wss://ws.kraken.com/v2");
    if (!ws_url) {
        return std::unexpected(ws_url.error());
    }
    auto ws_auth_url = ConfigParser::Str(section, "kraken", "ws_auth_url",
                                         "wss://ws-auth.kraken.com/v2");
    if (!ws_auth_url) {
        return std::unexpected(ws_auth_url.error());
    }
    bool live_trading = true;
    if (const auto* node = section ? section->get("live_trading") : nullptr) {
        if (!node->is_boolean()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[kraken] live_trading must be true or false");
        }
        live_trading = node->value_or(true);
    }
    return KrakenConfiguration(std::move(common->settings),
                               std::move(*rest_url), std::move(*ws_url),
                               std::move(*ws_auth_url), std::move(*creds),
                               live_trading);
}

Result<KrakenConfiguration> KrakenConfiguration::Load(
    const std::filesystem::path& path) {
    auto text = ReadFile(path);
    if (!text) {
        return std::unexpected(text.error());
    }
    return Parse(*text, ConfigParser::ForFile(path));
}

Result<BinanceUSConfiguration> BinanceUSConfiguration::Parse(
    std::string_view text, const LoadOptions& raw) {
    const auto options = ConfigParser::WithDefaults(raw);
    auto root = ConfigParser::ParseToml(text, "config");
    if (!root) {
        return std::unexpected(root.error());
    }
    auto common = ConfigParser::Common(*root, Provider::kBinanceUS, options);
    if (!common) {
        return std::unexpected(common.error());
    }
    const auto* section = (*root)["binanceus"].as_table();
    if (auto ok = ConfigParser::RejectSecrets(section, "binanceus"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = ConfigParser::RejectUnknownKeys(
            section, "binanceus", {"rest_url", "ws_url", "ws_api_url"});
        !ok) {
        return std::unexpected(ok.error());
    }
    auto creds = ConfigParser::Credentials<BinanceUSCredentials>(
        options, common->secrets, "binanceus", "BINANCEUS", "api_key",
        "api_secret", [](std::string k, std::string s) {
            return BinanceUSCredentials{std::move(k), std::move(s)};
        });
    if (!creds) {
        return std::unexpected(creds.error());
    }
    auto rest_url = ConfigParser::Str(section, "binanceus", "rest_url",
                                      "https://api.binance.us");
    if (!rest_url) {
        return std::unexpected(rest_url.error());
    }
    if (rest_url->empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "[binanceus] rest_url must not be empty");
    }
    auto ws_url = ConfigParser::Str(section, "binanceus", "ws_url",
                                    "wss://stream.binance.us:9443");
    if (!ws_url) {
        return std::unexpected(ws_url.error());
    }
    if (ws_url->empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "[binanceus] ws_url must not be empty");
    }
    auto ws_api_url =
        ConfigParser::Str(section, "binanceus", "ws_api_url",
                          "wss://ws-api.binance.us:443/ws-api/v3");
    if (!ws_api_url) {
        return std::unexpected(ws_api_url.error());
    }
    if (ws_api_url->empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "[binanceus] ws_api_url must not be empty");
    }
    return BinanceUSConfiguration(std::move(common->settings),
                                  std::move(*rest_url), std::move(*ws_url),
                                  std::move(*ws_api_url), std::move(*creds));
}

Result<BinanceUSConfiguration> BinanceUSConfiguration::Load(
    const std::filesystem::path& path) {
    auto text = ReadFile(path);
    if (!text) {
        return std::unexpected(text.error());
    }
    return Parse(*text, ConfigParser::ForFile(path));
}

Result<SchwabConfiguration> SchwabConfiguration::Parse(std::string_view text,
                                                       const LoadOptions& raw) {
    const auto options = ConfigParser::WithDefaults(raw);
    auto root = ConfigParser::ParseToml(text, "config");
    if (!root) {
        return std::unexpected(root.error());
    }
    auto common = ConfigParser::Common(*root, Provider::kSchwab, options);
    if (!common) {
        return std::unexpected(common.error());
    }
    const auto* section = (*root)["schwab"].as_table();
    if (auto ok = ConfigParser::RejectSecrets(section, "schwab"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = ConfigParser::RejectUnknownKeys(
            section, "schwab",
            {"redirect_uri", "token_file", "extended_hours",
             "takeover_reconnect_ms", "account_number", "live_trading"});
        !ok) {
        return std::unexpected(ok.error());
    }
    auto creds = ConfigParser::Credentials<SchwabCredentials>(
        options, common->secrets, "schwab", "SCHWAB", "app_key", "app_secret",
        [](std::string k, std::string s) {
            return SchwabCredentials{std::move(k), std::move(s)};
        });
    if (!creds) {
        return std::unexpected(creds.error());
    }
    auto token_file_str = ConfigParser::Str(section, "schwab", "token_file",
                                            "schwab_tokens.json");
    if (!token_file_str) {
        return std::unexpected(token_file_str.error());
    }
    std::filesystem::path token_file = *token_file_str;
    if (token_file.is_relative()) {
        token_file = options.base_dir / token_file;
    }
    const auto flag = [&](const char* key, bool fallback) -> Result<bool> {
        const auto* node = section ? section->get(key) : nullptr;
        if (!node) {
            return fallback;
        }
        if (!node->is_boolean()) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                std::string("[schwab] ") + key + " must be true or false");
        }
        return node->value_or(fallback);
    };
    auto extended_hours = flag("extended_hours", false);
    if (!extended_hours) {
        return std::unexpected(extended_hours.error());
    }
    auto live_trading = flag("live_trading", true);
    if (!live_trading) {
        return std::unexpected(live_trading.error());
    }
    std::chrono::milliseconds takeover_reconnect{0};
    if (const auto* node =
            section ? section->get("takeover_reconnect_ms") : nullptr) {
        const auto v =
            node->is_integer() ? node->value<std::int64_t>() : std::nullopt;
        if (!v || *v < 0) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[schwab] takeover_reconnect_ms must be a whole "
                             "number of milliseconds, 0 (never) or more");
        }
        takeover_reconnect = std::chrono::milliseconds(*v);
    }
    auto redirect_uri = ConfigParser::Str(section, "schwab", "redirect_uri",
                                          "https://127.0.0.1:8182");
    if (!redirect_uri) {
        return std::unexpected(redirect_uri.error());
    }
    auto account_number =
        ConfigParser::Str(section, "schwab", "account_number", "");
    if (!account_number) {
        return std::unexpected(account_number.error());
    }
    return SchwabConfiguration(std::move(common->settings),
                               std::move(*redirect_uri), std::move(token_file),
                               std::move(*creds), *extended_hours,
                               takeover_reconnect, std::move(*account_number),
                               *live_trading);
}

Result<SchwabConfiguration> SchwabConfiguration::Load(
    const std::filesystem::path& path) {
    auto text = ReadFile(path);
    if (!text) {
        return std::unexpected(text.error());
    }
    return Parse(*text, ConfigParser::ForFile(path));
}

Result<DatabentoConfiguration> DatabentoConfiguration::Parse(
    std::string_view text, const LoadOptions& raw) {
    const auto options = ConfigParser::WithDefaults(raw);
    auto root = ConfigParser::ParseToml(text, "config");
    if (!root) {
        return std::unexpected(root.error());
    }
    auto common = ConfigParser::Common(*root, Provider::kDatabento, options);
    if (!common) {
        return std::unexpected(common.error());
    }
    const auto* section = (*root)["databento"].as_table();
    if (auto ok = ConfigParser::RejectSecrets(section, "databento"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = ConfigParser::RejectUnknownKeys(
            section, "databento",
            {"rest_url", "dataset", "venue", "extended_hours"});
        !ok) {
        return std::unexpected(ok.error());
    }
    std::optional<DatabentoCredentials> creds;
    if (auto key = ConfigParser::Secret(options, common->secrets, "databento",
                                        "api_key",
                                        "KESTREL_DATABENTO_API_KEY")) {
        creds = DatabentoCredentials{std::move(*key)};
    }
    auto rest_url = ConfigParser::Str(section, "databento", "rest_url",
                                      "https://hist.databento.com");
    if (!rest_url) {
        return std::unexpected(rest_url.error());
    }
    auto dataset =
        ConfigParser::Str(section, "databento", "dataset", "EQUS.MINI");
    if (!dataset) {
        return std::unexpected(dataset.error());
    }
    if (dataset->empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "[databento] dataset must not be empty");
    }
    auto venue =
        ConfigParser::Str(section, "databento", "venue", "databento");
    if (!venue) {
        return std::unexpected(venue.error());
    }
    if (venue->empty() ||
        std::ranges::any_of(*venue, [](unsigned char c) {
            return std::isspace(c) != 0 || c < 0x20 || c == 0x7f;
        })) {
        return MakeError(
            ErrorCategory::kInvalidArgument,
            "[databento] venue must be a non-empty string without whitespace");
    }
    const std::string upper_venue = ConfigParser::ToUpper(*venue);
    if (upper_venue == "KRAKEN" || upper_venue == "BINANCEUS" ||
        upper_venue == "SCHWAB" || upper_venue == "PAPER" ||
        upper_venue == "IBKR") {
        return MakeError(
            ErrorCategory::kInvalidArgument,
            "[databento] venue cannot be reserved venue \"" + *venue + "\"");
    }
    bool extended_hours = false;
    if (const auto* node = section ? section->get("extended_hours") : nullptr) {
        if (!node->is_boolean()) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "[databento] extended_hours must be true or false");
        }
        extended_hours = node->value_or(false);
    }
    return DatabentoConfiguration(std::move(common->settings),
                                  std::move(*rest_url), std::move(*dataset),
                                  std::move(*venue), extended_hours,
                                  std::move(creds));
}

Result<DatabentoConfiguration> DatabentoConfiguration::Load(
    const std::filesystem::path& path) {
    auto text = ReadFile(path);
    if (!text) {
        return std::unexpected(text.error());
    }
    return Parse(*text, ConfigParser::ForFile(path));
}

Result<IbkrConfiguration> IbkrConfiguration::Parse(std::string_view text,
                                                  const LoadOptions& raw) {
    const auto options = ConfigParser::WithDefaults(raw);
    auto root = ConfigParser::ParseToml(text, "config");
    if (!root) {
        return std::unexpected(root.error());
    }
    auto common = ConfigParser::Common(*root, Provider::kIbkr, options);
    if (!common) {
        return std::unexpected(common.error());
    }
    const auto* section = (*root)["ibkr"].as_table();
    if (auto ok = ConfigParser::RejectSecrets(section, "ibkr"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = ConfigParser::RejectUnknownKeys(
            section, "ibkr",
            {"host", "port", "client_id", "exchange", "currency",
             "roll_days_before_expiry", "extended_hours", "market_data"});
        !ok) {
        return std::unexpected(ok.error());
    }
    auto host = ConfigParser::Str(section, "ibkr", "host", "127.0.0.1");
    if (!host) {
        return std::unexpected(host.error());
    }
    if (host->empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "[ibkr] host must not be empty");
    }
    auto port = ConfigParser::IntIn(section, "ibkr", "port", 4002, 1, 65535);
    if (!port) {
        return std::unexpected(port.error());
    }
    auto client_id = ConfigParser::IntIn(section, "ibkr", "client_id", 1, 0,
                                         std::numeric_limits<int>::max());
    if (!client_id) {
        return std::unexpected(client_id.error());
    }
    auto exchange = ConfigParser::Str(section, "ibkr", "exchange", "CME");
    if (!exchange) {
        return std::unexpected(exchange.error());
    }
    auto currency = ConfigParser::Str(section, "ibkr", "currency", "USD");
    if (!currency) {
        return std::unexpected(currency.error());
    }
    if (exchange->empty() || currency->empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "[ibkr] exchange and currency must not be empty");
    }
    auto roll_days = ConfigParser::IntIn(
        section, "ibkr", "roll_days_before_expiry", 8, 0, 60);
    if (!roll_days) {
        return std::unexpected(roll_days.error());
    }
    bool extended_hours = false;
    if (const auto* node = section ? section->get("extended_hours") : nullptr) {
        if (!node->is_boolean()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "[ibkr] extended_hours must be true or false");
        }
        extended_hours = node->value_or(false);
    }
    auto market_data = ConfigParser::Str(section, "ibkr", "market_data", "live");
    if (!market_data) {
        return std::unexpected(market_data.error());
    }
    if (*market_data != "live" && *market_data != "delayed") {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "[ibkr] market_data must be \"live\" or \"delayed\"");
    }
    return IbkrConfiguration(
        std::move(common->settings), std::move(*host), *port, *client_id,
        ConfigParser::ToUpper(*exchange), ConfigParser::ToUpper(*currency),
        *roll_days, extended_hours, *market_data == "delayed");
}

Result<IbkrConfiguration> IbkrConfiguration::Load(
    const std::filesystem::path& path) {
    auto text = ReadFile(path);
    if (!text) {
        return std::unexpected(text.error());
    }
    return Parse(*text, ConfigParser::ForFile(path));
}

Result<std::unique_ptr<Configuration>> LoadConfiguration(
    const std::filesystem::path& path) {
    auto text = ReadFile(path);
    if (!text) {
        return std::unexpected(text.error());
    }
    auto root = ConfigParser::ParseToml(*text, path.string());
    if (!root) {
        return std::unexpected(root.error());
    }
    const auto provider = (*root)["general"]["provider"].value<std::string>();
    if (!provider) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "[general] provider is required");
    }

    const auto options = ConfigParser::ForFile(path);
    auto wrap = [](auto result) -> Result<std::unique_ptr<Configuration>> {
        if (!result) {
            return std::unexpected(result.error());
        }
        return std::make_unique<std::remove_cvref_t<decltype(*result)>>(
            std::move(*result));
    };
    if (*provider == "kraken") {
        return wrap(KrakenConfiguration::Parse(*text, options));
    }
    if (*provider == "binanceus") {
        return wrap(BinanceUSConfiguration::Parse(*text, options));
    }
    if (*provider == "schwab") {
        return wrap(SchwabConfiguration::Parse(*text, options));
    }
    if (*provider == "databento") {
        return wrap(DatabentoConfiguration::Parse(*text, options));
    }
    if (*provider == "ibkr") {
        return wrap(IbkrConfiguration::Parse(*text, options));
    }
    return MakeError(
        ErrorCategory::kInvalidArgument,
        "unknown provider '" + *provider +
            "' (expected schwab, kraken, binanceus, databento or ibkr)");
}

}  // namespace kestrel::config
