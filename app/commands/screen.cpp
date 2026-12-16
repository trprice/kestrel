#include "screen.hpp"

#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <cctype>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "command.hpp"
#include "common.hpp"
#include "kestrel/db/screen_store.hpp"
#include "kestrel/factory.hpp"

namespace kestrel::app {

namespace {

// A stock screen from Schwab's market movers and quotes (see RunScreen):
// which liquid stocks are moving on unusual volume today. GETs to Schwab's
// market data only: nothing placed, no streamer connection (so it can run
// beside the recorder or a live run); saved to the [database] only with
// --store.
class ScreenCommand : public Command {
   public:
    ScreenCommand(ScreenOptions options, bool store)
        : mOptions(std::move(options)), mStore(store) {}

    int Run(const config::Configuration& config) override {
        if (config.GetProvider() != config::Provider::kSchwab) {
            spdlog::error(
                "screen: needs provider = \"schwab\" (it reads Schwab's market "
                "movers)");
            return 2;
        }
        // Connected first, so a missing [database] costs no requests.
        std::shared_ptr<db::ScreenStore> store;
        if (mStore) {
            auto database = OpenDatabase(config);
            if (!database) {
                spdlog::error("screen: --store: {}",
                              database.error().ToString());
                return 1;
            }
            store = std::make_shared<db::ScreenStore>(std::move(*database));
        }
        auto api = CreateSchwabApi(config);
        if (!api) {
            spdlog::error("screen: {}", api.error().ToString());
            return 1;
        }
        auto screener = std::make_shared<data::SchwabScreener>(
            std::move(*api), data::SchwabScreener::Options{});
        ScreenSource source;
        source.movers = [screener](data::MoversIndex index,
                                   data::MoversSort sort, int frequency) {
            return screener->Movers(index, sort, frequency);
        };
        source.quotes = [screener](const std::vector<std::string>& symbols) {
            return screener->Quotes(symbols);
        };
        if (store) {
            source.store = [store](const db::ScreenRecord& record) {
                return store->Save(record);
            };
        }
        return RunScreen(mOptions, source, std::cout, std::cerr);
    }

   private:
    ScreenOptions mOptions;
    bool mStore;
};

struct Args {
    std::vector<std::string> indexes;
    std::vector<std::string> sorts;
    int frequency = 0;
    std::vector<std::string> symbols;
    std::vector<std::string> symbol_files;
    bool no_movers = false;
    std::string min_price = "5";
    double min_avg_volume = 1'000'000;
    double min_dollar_volume = 0;
    double max_spread_bps = 20;
    double min_relative_volume = 0;
    double min_pace = 0;
    double min_change = 0;
    double min_gap = 0;
    double max_below_high = 0;
    std::string direction = "either";
    std::string order = "change";
    std::size_t limit = 0;
    std::string format = "table";
    bool all_types = false;
    bool show_dropped = false;
    bool store = false;
};

CLI::Validator IndexValidator() {
    return CLI::Validator(
        [](std::string& text) -> std::string {
            auto index = data::ParseMoversIndex(text);
            return index ? std::string() : index.error().message;
        },
        "INDEX", "movers index");
}

CLI::Validator SortValidator() {
    return CLI::Validator(
        [](std::string& text) -> std::string {
            auto sort = data::ParseMoversSort(text);
            return sort ? std::string() : sort.error().message;
        },
        "SORT", "movers sort");
}

CLI::Validator DirectionValidator() {
    return CLI::Validator(
        [](std::string& text) -> std::string {
            auto direction = data::ParseScreenDirection(text);
            return direction ? std::string() : direction.error().message;
        },
        "DIRECTION", "direction");
}

CLI::Validator OrderValidator() {
    return CLI::Validator(
        [](std::string& text) -> std::string {
            auto order = data::ParseScreenOrder(text);
            return order ? std::string() : order.error().message;
        },
        "ORDER", "order");
}

CLI::Validator PriceValidator() {
    return CLI::Validator(
        [](std::string& text) -> std::string {
            auto price = types::Decimal::Parse(text);
            if (!price) {
                return "not a number: " + text;
            }
            return price->IsNegative() ? "must not be negative" : std::string();
        },
        "PRICE", "price");
}

// A finite number not below zero (CLI::NonNegativeNumber lets NaN through,
// which would turn a filter off).
CLI::Validator LimitValidator() {
    return CLI::Validator(
        [](std::string& text) -> std::string {
            double value = 0;
            // from_chars takes no leading '+', which "+2" may well have.
            const char* const first =
                text.data() + (text.starts_with('+') ? 1 : 0);
            const char* const last = text.data() + text.size();
            const auto [end, error] = std::from_chars(first, last, value);
            if (error != std::errc() || end != last) {
                return "not a number: " + text;
            }
            if (!std::isfinite(value)) {
                return "must be a finite number";
            }
            return value < 0 ? "must not be negative" : std::string();
        },
        "NUMBER", "limit");
}

// The parsed value of an option its validator has already accepted; a usage
// error, not a crash, should the two ever disagree.
template <typename T>
T Validated(types::Result<T> parsed, const std::string& option) {
    if (!parsed) {
        throw CLI::ValidationError(option, parsed.error().message);
    }
    return std::move(*parsed);
}

// " aapl " -> "AAPL": Schwab's symbols are upper case.
std::string NormalizeWatchSymbol(std::string text) {
    const auto first = text.find_first_not_of(" \t");
    const auto last = text.find_last_not_of(" \t");
    text = first == std::string::npos ? std::string()
                                      : text.substr(first, last - first + 1);
    for (char& c : text) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return text;
}

}  // namespace

void AddScreenCommand(CLI::App& app, CommandSlot& slot) {
    auto* sub = AddSubcommand(
        app, "screen",
        "A stock screen from Schwab's market movers and your own symbols: "
        "the top movers of --index by each --sort, plus --symbol and "
        "--symbol-file, quoted and kept if liquid (price, 10-day average "
        "volume, spread) and, if asked, active (relative volume, pace, "
        "move, gap, 52-week high). Places nothing; saves to the [database] "
        "only with --store; provider = \"schwab\"");
    auto args = std::make_shared<Args>();
    sub->add_option("--index", args->indexes,
                    "Movers of: DJI, COMPX, SPX, NYSE, NASDAQ, OTCBB, "
                    "INDEX_ALL or EQUITY_ALL (repeatable; default EQUITY_ALL)")
        ->check(IndexValidator());
    sub->add_option("--sort", args->sorts,
                    "Ranked by: up, down, volume or trades (repeatable; "
                    "default up, down and volume)")
        ->check(SortValidator());
    sub->add_option("--frequency", args->frequency,
                    "Schwab's movers frequency: 0, 1, 5, 10, 30 or 60 "
                    "(default 0)")
        ->check(CLI::IsMember({0, 1, 5, 10, 30, 60}));
    sub->add_option("--symbol", args->symbols,
                    "Also screen this symbol, as Schwab spells it "
                    "(repeatable, or comma-separated): a watchlist")
        ->delimiter(',');
    sub->add_option("--symbol-file", args->symbol_files,
                    "Also screen the symbols in this file, separated by "
                    "commas, spaces or lines, '#' starting a comment "
                    "(repeatable): a universe of your own")
        ->check(CLI::ExistingFile);
    sub->add_flag("--no-movers", args->no_movers,
                  "Screen only --symbol and --symbol-file, without movers");
    sub->add_option("--min-price", args->min_price,
                    "Lowest last price kept, 0 for none (default 5)")
        ->check(PriceValidator());
    sub->add_option("--min-avg-volume", args->min_avg_volume,
                    "Lowest 10-day average volume kept, in shares, 0 for none "
                    "(default 1000000)")
        ->check(LimitValidator());
    sub->add_option("--min-dollar-volume", args->min_dollar_volume,
                    "Lowest 10-day average volume times the last price kept, "
                    "in dollars, 0 for none (default 0)")
        ->check(LimitValidator());
    sub->add_option("--max-spread-bps", args->max_spread_bps,
                    "Widest bid-ask spread kept, in bps of the midpoint, 0 for "
                    "none (default 20)")
        ->check(LimitValidator());
    sub->add_option("--min-rel-volume", args->min_relative_volume,
                    "Lowest volume today over the 10-day average kept, 0 for "
                    "none (default 0)")
        ->check(LimitValidator());
    sub->add_option("--min-pace", args->min_pace,
                    "Lowest relative volume over the share of the regular "
                    "session gone kept (1 is an ordinary day's pace), 0 for "
                    "none (default 0)")
        ->check(LimitValidator());
    sub->add_option("--min-change", args->min_change,
                    "Smallest move from the previous close kept, in percent "
                    "either way, 0 for none (default 0)")
        ->check(LimitValidator());
    sub->add_option("--direction", args->direction,
                    "Keep only stocks up or down from the previous close: "
                    "either, up or down (default either)")
        ->check(DirectionValidator());
    sub->add_option("--min-gap", args->min_gap,
                    "Smallest gap of today's open from the previous close "
                    "kept, in percent either way, 0 for none (default 0)")
        ->check(LimitValidator());
    sub->add_option("--max-below-high", args->max_below_high,
                    "Furthest under the 52-week high kept, in percent, 0 for "
                    "none (default 0)")
        ->check(LimitValidator());
    sub->add_option("--order", args->order,
                    "Rank the kept by: change, rel-volume, pace, volume, "
                    "dollar-volume, gap (largest first) or spread (narrowest "
                    "first) (default change)")
        ->check(OrderValidator());
    sub->add_option("--limit", args->limit,
                    "Print at most this many kept stocks, 0 for all "
                    "(default 0)");
    sub->add_option("--format", args->format,
                    "table, csv (every figure) or symbols (one a line); with "
                    "csv or symbols only the stocks go to stdout, the rest to "
                    "stderr (default table)")
        ->check(CLI::IsMember({"table", "csv", "symbols"}));
    sub->add_flag("--store", args->store,
                  "Save the screen, every symbol and why it was kept or "
                  "dropped, in the [database] (tables screens and "
                  "screen_rows)");
    sub->add_flag("--all-types", args->all_types,
                  "Keep symbols that are not stocks or ETFs");
    sub->add_flag("--show-dropped", args->show_dropped,
                  "List each symbol left out and why");
    sub->callback([&slot, args] {
        ScreenOptions opts;
        if (!args->indexes.empty()) {
            opts.indexes.clear();
            for (const auto& text : args->indexes) {
                opts.indexes.push_back(
                    Validated(data::ParseMoversIndex(text), "--index"));
            }
        }
        if (!args->sorts.empty()) {
            opts.sorts.clear();
            for (const auto& text : args->sorts) {
                opts.sorts.push_back(
                    Validated(data::ParseMoversSort(text), "--sort"));
            }
        }
        opts.frequency = args->frequency;
        for (const auto& text : args->symbols) {
            auto symbol = NormalizeWatchSymbol(text);
            if (!symbol.empty()) {
                opts.symbols.push_back(std::move(symbol));
            }
        }
        for (const auto& path : args->symbol_files) {
            std::ifstream file(path);
            std::ostringstream text;
            text << file.rdbuf();
            if (!file && !file.eof()) {
                throw CLI::ValidationError("--symbol-file",
                                           "cannot read " + path);
            }
            for (auto& symbol : detail::ParseSymbolList(text.str())) {
                opts.symbols.push_back(std::move(symbol));
            }
        }
        if (args->no_movers && opts.symbols.empty()) {
            throw CLI::ValidationError(
                "--no-movers",
                "needs a symbol from --symbol or --symbol-file, and none is "
                "left once blanks and comments are removed");
        }
        opts.no_movers = args->no_movers;
        opts.filters.min_price =
            Validated(types::Decimal::Parse(args->min_price), "--min-price");
        opts.filters.min_avg_volume = args->min_avg_volume;
        opts.filters.min_dollar_volume = args->min_dollar_volume;
        opts.filters.max_spread_bps = args->max_spread_bps;
        opts.filters.min_relative_volume = args->min_relative_volume;
        opts.filters.min_pace = args->min_pace;
        opts.filters.min_abs_change_pct = args->min_change;
        opts.filters.min_abs_gap_pct = args->min_gap;
        opts.filters.max_below_high_pct = args->max_below_high;
        opts.filters.direction = Validated(
            data::ParseScreenDirection(args->direction), "--direction");
        opts.filters.order =
            Validated(data::ParseScreenOrder(args->order), "--order");
        opts.filters.equities_only = !args->all_types;
        opts.show_dropped = args->show_dropped;
        opts.limit = args->limit;
        opts.format = args->format == "csv"       ? ScreenFormat::kCsv
                      : args->format == "symbols" ? ScreenFormat::kSymbols
                                                  : ScreenFormat::kTable;
        if (opts.format != ScreenFormat::kTable) {
            // Log lines would land among the CSV or symbols on stdout. Done
            // here, before the config is loaded, so its errors (and the
            // provider check's) go to stderr too.
            // Looked up first: registering a name twice throws.
            auto logger = spdlog::get("kestrel_screen");
            if (!logger) {
                logger = spdlog::stderr_color_mt("kestrel_screen");
            }
            spdlog::set_default_logger(std::move(logger));
        }
        slot = std::make_unique<ScreenCommand>(std::move(opts), args->store);
    });
}

}  // namespace kestrel::app
