#include "account.hpp"

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "command.hpp"
#include "common.hpp"

namespace kestrel::app {

namespace {

// Reads the account through the configured venue and prints it. Every call to
// the venue is a read: nothing is placed, cancelled or changed. With --store
// the account's fills are also synced into the database (account_fills); with
// --backfill-orders, unchecked Binance.US fills in account_fills are looked up
// on the venue and Kestrel's orders recorded in run_orders; with --check-run,
// a recorded run's fills are checked against account_fills (last, after any
// sync or backfill). --check-run alone reads only the database, never the
// venue.
class AccountCommand : public Command {
   public:
    explicit AccountCommand(AccountOptions options)
        : mOptions(std::move(options)) {}

    int Run(const config::Configuration& config) override {
        AccountDeps deps;
        deps.open_database = OpenDatabase;
        return RunAccountCommand(config, mOptions, deps);
    }

   private:
    AccountOptions mOptions;
};

struct Args {
    int days = 7;
    std::string order_id;
    bool store = false;
    bool backfill_orders = false;
    std::int64_t check_run = 0;
};

}  // namespace

void AddAccountCommand(CLI::App& app, CommandSlot& slot) {
    auto* sub = AddSubcommand(
        app, "account",
        "Print the venue's balances, positions, open orders and the fills of "
        "the last --days days for the configured symbols (on Kraken, also the "
        "account's maker and taker fees on them), and one order with "
        "--order. Read-only on the venue: places and cancels nothing. "
        "--check-run alone reads only the [database]");
    auto args = std::make_shared<Args>();
    auto* days_opt =
        sub->add_option("--days", args->days,
                        "How many days of fills (default 7)")
            ->check(CLI::Range(1, 90));
    sub->add_option("--order", args->order_id,
                    "Also look up this order ID (GetOrder)");
    sub->add_flag("--store", args->store,
                  "Also sync the account's fills and sync marks into the "
                  "[database] (account_fills, account_fill_syncs): from an "
                  "hour before the last sync mark (or newest stored fill if "
                  "unmarked), or --days back the first time. Live mode only");
    sub->add_flag("--backfill-orders", args->backfill_orders,
                  "Look up unchecked account_fills orders on Binance.US "
                  "(weight 4 each) and record Kestrel's orders in run_orders. "
                  "Live mode only");
    auto* check_opt =
        sub->add_option(
               "--check-run", args->check_run,
               "Check live run RUN_ID's fills against account_fills: venue "
               "fills of its orders it missed, its fills the venue lacks, and "
               "mismatched quantity, price or fee (exit 1 if any; 3 if "
               "account_fills was not synced through the run's end). Alone, "
               "reads only the [database]; with --store or --backfill-orders, "
               "runs after it")
            ->check(CLI::Range(std::int64_t{1},
                               std::numeric_limits<std::int64_t>::max()))
            ->type_name("RUN_ID");
    sub->callback([&slot, args, days_opt, check_opt] {
        AccountOptions opts;
        opts.days = args->days;
        opts.days_set = days_opt->count() > 0;
        opts.order_id = args->order_id;
        opts.store = args->store;
        opts.backfill_orders = args->backfill_orders;
        if (check_opt->count() > 0) {
            opts.check_run = args->check_run;
        }
        slot = std::make_unique<AccountCommand>(std::move(opts));
    });
}

}  // namespace kestrel::app
