#include <spdlog/spdlog.h>

#include <algorithm>
#include <iostream>

#include "command.hpp"
#include "common.hpp"
#include "kestrel/db/account_fill_store.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/trading/binanceus_trading_venue.hpp"
#include "kestrel/trading/kraken_trading_venue.hpp"

namespace kestrel::app {

namespace {

void PrintOrder(const types::OrderStatus& o) {
    std::cout << "order " << o.order_id << " " << o.symbol << " "
              << types::ToString(o.side) << " " << types::ToString(o.type)
              << " " << types::ToString(o.time_in_force)
              << " qty=" << o.quantity << " filled=" << o.filled_quantity;
    if (o.limit_price) {
        std::cout << " limit=" << *o.limit_price;
    }
    if (o.stop_price) {
        std::cout << " stop=" << *o.stop_price;
    }
    if (o.average_fill_price) {
        std::cout << " avg=" << *o.average_fill_price;
    }
    std::cout << " state=" << types::ToString(o.state)
              << " created=" << types::FormatIso8601(o.created_time)
              << " updated=" << types::FormatIso8601(o.updated_time);
    if (!o.client_order_id.empty()) {
        std::cout << " client_id=" << o.client_order_id;
    }
    if (!o.oco_id.empty()) {
        std::cout << " oco=" << o.oco_id;
    }
    if (o.reason) {
        std::cout << " reason=\"" << *o.reason << "\"";
    }
    std::cout << '\n';
}

// "0.26% (26 bps)": Kraken's percent, and the basis points [paper]
// maker_fee_bps / taker_fee_bps take.
std::string Percent(const types::Decimal& percent) {
    return percent.Normalized().ToString() + "% (" +
           (percent * types::Decimal::FromInt(100)).Normalized().ToString() +
           " bps)";
}

void PrintFees(const trading::KrakenTradingVenue::Fees& fees) {
    std::cout << "fee volume: " << fees.volume << " " << fees.volume_asset
              << " (Kraken's 30-day volume, which sets the tier)\n";
    for (const auto& pair : fees.pairs) {
        std::cout << "fee " << pair.symbol << ": maker="
                  << (pair.maker ? Percent(pair.maker->percent) : "as taker")
                  << " taker=" << Percent(pair.taker.percent);
        const auto& next = pair.taker;
        if (next.next_percent && next.next_volume) {
            std::cout << "; next tier at " << next.next_volume->Normalized()
                      << " " << fees.volume_asset << ": maker="
                      << (pair.maker && pair.maker->next_percent
                              ? Percent(*pair.maker->next_percent)
                              : "as taker")
                      << " taker=" << Percent(*next.next_percent);
        } else {
            std::cout << "; lowest tier";
        }
        std::cout << '\n';
    }
}

void PrintBackfill(const db::OrderBackfill& b) {
    std::cout << "backfilled orders: checked " << b.checked << " (" << b.kestrel
              << " kestrel, " << b.matched_runs << " matched to runs, "
              << b.external << " external)";
    if (b.from_run_orders > 0) {
        std::cout << "; " << b.from_run_orders
                  << (b.from_run_orders == 1 ? " fill" : " fills")
                  << " copied from run_orders";
    }
    if (b.failed > 0) {
        std::cout << "; " << b.failed << " failed";
    }
    std::cout << '\n';
}

// Reads the account through the configured venue and prints it. Every call to
// the venue is a read: nothing is placed, cancelled or changed. With --store
// the account's fills are also synced into the database (account_fills); with
// --backfill-orders, unchecked Binance.US fills in account_fills are looked up
// on the venue and Kestrel's orders recorded in run_orders.
class AccountCommand : public Command {
   public:
    AccountCommand(int days, bool days_set, std::string order_id, bool store,
                   bool backfill_orders)
        : mDays(days),
          mDaysSet(days_set),
          mOrderId(std::move(order_id)),
          mStore(store),
          mBackfillOrders(backfill_orders) {}

    int Run(const config::Configuration& config) override {
        if (mStore && config.GetMode() != config::Mode::kLive) {
            // A paper venue's fills are made up afresh by every process, so
            // only a live account's history is worth keeping.
            spdlog::error(
                "account --store needs mode = \"live\": a paper venue "
                "has no history to keep");
            return 2;
        }
        if (mBackfillOrders) {
            if (config.GetProvider() != config::Provider::kBinanceUS) {
                spdlog::error(
                    "account --backfill-orders is only supported for "
                    "provider = \"binanceus\" (got {})",
                    config::ToString(config.GetProvider()));
                return 2;
            }
            if (config.GetMode() != config::Mode::kLive) {
                spdlog::error(
                    "account --backfill-orders needs mode = \"live\": a paper "
                    "venue has no history to backfill");
                return 2;
            }
        }

        std::shared_ptr<db::Database> database;
        std::unique_ptr<db::AccountFillStore> fill_store;
        if (mStore || mBackfillOrders) {
            auto opened = OpenDatabase(config);
            if (!opened) {
                spdlog::error("database: {}", opened.error().ToString());
                return 1;
            }
            database = std::move(*opened);
            if (mStore) {
                fill_store = std::make_unique<db::AccountFillStore>(database);
            }
        }

        auto components = CreateComponents(config);
        if (!components) {
            spdlog::error("startup: {}", components.error().ToString());
            return 1;
        }
        auto& venue = *components->venue;
        spdlog::info("provider={} mode={} venue={}",
                     config::ToString(config.GetProvider()),
                     config::ToString(config.GetMode()), venue.Name());
        if (mBackfillOrders && !mStore && mOrderId.empty() && !mDaysSet) {
            return RunBackfill(venue, *database) ? 0 : 1;
        }
        bool ok = true;

        if (auto balances = venue.GetBalances()) {
            for (const auto& b : *balances) {
                std::cout << "balance " << b.asset << ": total=" << b.total
                          << " available=" << b.available
                          << " locked=" << b.locked << '\n';
            }
        } else {
            spdlog::error("balances: {}", balances.error().ToString());
            ok = false;
        }

        // Only Kraken's venue reads its fees from the account, for the
        // [general] symbols.
        auto* kraken = dynamic_cast<trading::KrakenTradingVenue*>(&venue);
        if (kraken && !config.GetSymbols().empty()) {
            if (auto fees = kraken->GetFees(config.GetSymbols())) {
                PrintFees(*fees);
            } else {
                spdlog::error("fees: {}", fees.error().ToString());
                ok = false;
            }
        }

        if (auto positions = venue.GetPositions()) {
            if (positions->empty()) {
                std::cout << "positions: none reported\n";
            }
            for (const auto& p : *positions) {
                std::cout << "position " << p.symbol << ": qty=" << p.quantity
                          << " avg=" << p.average_price
                          << " realized=" << p.realized_pnl << '\n';
            }
        } else {
            spdlog::error("positions: {}", positions.error().ToString());
            ok = false;
        }

        if (auto open = venue.GetOpenOrders()) {
            std::cout << "open orders: " << open->size() << '\n';
            for (const auto& o : *open) {
                PrintOrder(o);
            }
        } else {
            spdlog::error("open orders: {}", open.error().ToString());
            ok = false;
        }

        // With --store, one fetch serves both the listing and the sync: it
        // starts at the earlier of the two.
        const std::string venue_name(venue.Name());
        const auto since = types::Now() - std::chrono::days(mDays);
        types::Timestamp fetch_from = since;
        if (fill_store) {
            auto start = db::SyncStart(*fill_store, venue_name,
                                       config.GetSymbols(), since);
            if (start) {
                fetch_from = std::min(fetch_from, *start);
            } else {
                spdlog::error("storing fills: {}", start.error().ToString());
                fill_store.reset();
                ok = false;
            }
        }
        if (auto fills = venue.GetFills(fetch_from)) {
            const auto shown = std::ranges::count_if(
                *fills, [&](const types::Fill& f) { return f.time >= since; });
            std::cout << "fills since " << types::FormatIso8601(since) << ": "
                      << shown << '\n';
            for (const auto& f : *fills) {
                if (f.time < since) {
                    continue;
                }
                std::cout << types::FormatIso8601(f.time) << " " << f.symbol
                          << " " << types::ToString(f.side) << " " << f.quantity
                          << " @ " << f.price << " fee=" << f.fee << " "
                          << f.fee_asset << " "
                          << (f.liquidity == types::Liquidity::kMaker ? "maker"
                                                                      : "taker")
                          << " order=" << f.order_id << " fill=" << f.fill_id
                          << '\n';
            }
            if (fill_store) {
                if (auto stored = fill_store->Save(venue_name, *fills)) {
                    std::cout << "stored fills: fetched " << fills->size()
                              << " since " << types::FormatIso8601(fetch_from)
                              << ", " << *stored << " new\n";
                } else {
                    spdlog::error("storing fills: {}",
                                  stored.error().ToString());
                    ok = false;
                }
            }
        } else {
            spdlog::error("fills: {}", fills.error().ToString());
            ok = false;
        }

        if (!mOrderId.empty()) {
            if (auto order = venue.GetOrder(mOrderId)) {
                PrintOrder(*order);
            } else {
                spdlog::error("order {}: {}", mOrderId,
                              order.error().ToString());
                ok = false;
            }
        }
        if (mBackfillOrders && !RunBackfill(venue, *database)) {
            ok = false;
        }
        return ok ? 0 : 1;
    }

   private:
    static bool RunBackfill(trading::TradingVenue& venue,
                            db::Database& database) {
        auto* binance = dynamic_cast<trading::BinanceUSTradingVenue*>(&venue);
        if (!binance) {
            spdlog::error(
                "account --backfill-orders needs a live binanceus venue");
            return false;
        }
        auto backfilled = db::BackfillAccountOrders(*binance, database);
        if (!backfilled) {
            spdlog::error("backfilling orders: {}",
                          backfilled.error().ToString());
            return false;
        }
        PrintBackfill(*backfilled);
        return backfilled->failed == 0;
    }

    int mDays;
    bool mDaysSet;
    std::string mOrderId;
    bool mStore;
    bool mBackfillOrders;
};

struct Args {
    int days = 7;
    std::string order_id;
    bool store = false;
    bool backfill_orders = false;
};

}  // namespace

void AddAccountCommand(CLI::App& app, CommandSlot& slot) {
    auto* sub = AddSubcommand(
        app, "account",
        "Print the venue's balances, positions, open orders and the fills of "
        "the last --days days for the configured symbols (on Kraken, also the "
        "account's maker and taker fees on them), and one order with "
        "--order. Read-only on the venue: places and cancels nothing");
    auto args = std::make_shared<Args>();
    auto* days_opt =
        sub->add_option("--days", args->days,
                        "How many days of fills (default 7)")
            ->check(CLI::Range(1, 90));
    sub->add_option("--order", args->order_id,
                    "Also look up this order ID (GetOrder)");
    sub->add_flag("--store", args->store,
                  "Also sync the account's fills into the [database] "
                  "(account_fills): from an hour before the newest stored "
                  "fill, or --days "
                  "back the first time. Live mode only");
    sub->add_flag("--backfill-orders", args->backfill_orders,
                  "Look up unchecked account_fills orders on Binance.US "
                  "(weight 4 each) and record Kestrel's orders in run_orders. "
                  "Live mode only");
    sub->callback([&slot, args, days_opt] {
        slot = std::make_unique<AccountCommand>(
            args->days, days_opt->count() > 0, args->order_id, args->store,
            args->backfill_orders);
    });
}

}  // namespace kestrel::app
