#pragma once

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kestrel/config/configuration.hpp"
#include "kestrel/db/account_fill_store.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/trading/binanceus_trading_venue.hpp"
#include "kestrel/trading/kraken_trading_venue.hpp"

namespace kestrel::app {

// --check-run's exit codes: the fills agree and the check covered the whole
// run; they disagree (or the check, or with --store anything else the command
// reads, failed); or they agree as far as account_fills was synced, which is
// not through the run's end, so a script can sync (--store) and check again.
// Not 2, which the command line keeps for usage errors.
inline constexpr int kCheckClean = 0;
inline constexpr int kCheckFailed = 1;
inline constexpr int kCheckIncomplete = 3;

struct AccountOptions {
    int days = 7;
    bool days_set = false;
    std::string order_id;
    bool store = false;
    bool backfill_orders = false;
    std::optional<std::int64_t> check_run;
};

struct AccountDeps {
    std::function<types::Result<std::shared_ptr<db::Database>>(
        const config::Configuration&)>
        open_database;
    std::function<types::Result<Components>(const config::Configuration&)>
        create_components = CreateComponents;
    std::function<types::Result<types::Timestamp>(
        const std::shared_ptr<db::Database>&, const std::string& venue,
        const std::vector<types::Symbol>& symbols,
        types::Timestamp first_since)>
        sync_start;
    std::function<types::Result<std::size_t>(
        const std::shared_ptr<db::Database>&, const std::string& venue,
        const std::vector<types::Symbol>& symbols,
        std::span<const types::Fill> fills, types::Timestamp fetch_started)>
        save_and_mark;
    std::function<types::Result<db::OrderBackfill>(
        trading::TradingVenue&, const std::shared_ptr<db::Database>&)>
        backfill_orders;
    std::function<types::Result<db::RunFillCheck>(
        const std::shared_ptr<db::Database>&, std::int64_t)>
        check_run;
};

namespace detail {

inline void PrintAccountOrder(std::ostream& out, const types::OrderStatus& o) {
    out << "order " << o.order_id << " " << o.symbol << " "
        << types::ToString(o.side) << " " << types::ToString(o.type) << " "
        << types::ToString(o.time_in_force) << " qty=" << o.quantity
        << " filled=" << o.filled_quantity;
    if (o.limit_price) {
        out << " limit=" << *o.limit_price;
    }
    if (o.stop_price) {
        out << " stop=" << *o.stop_price;
    }
    if (o.average_fill_price) {
        out << " avg=" << *o.average_fill_price;
    }
    out << " state=" << types::ToString(o.state)
        << " created=" << types::FormatIso8601(o.created_time)
        << " updated=" << types::FormatIso8601(o.updated_time);
    if (!o.client_order_id.empty()) {
        out << " client_id=" << o.client_order_id;
    }
    if (!o.oco_id.empty()) {
        out << " oco=" << o.oco_id;
    }
    if (o.reason) {
        out << " reason=\"" << *o.reason << "\"";
    }
    out << '\n';
}

// "0.26% (26 bps)": Kraken's percent, and the basis points [paper]
// maker_fee_bps / taker_fee_bps take.
inline std::string FormatPercent(const types::Decimal& percent) {
    return percent.Normalized().ToString() + "% (" +
           (percent * types::Decimal::FromInt(100)).Normalized().ToString() +
           " bps)";
}

inline void PrintKrakenFees(std::ostream& out,
                            const trading::KrakenTradingVenue::Fees& fees) {
    out << "fee volume: " << fees.volume << " " << fees.volume_asset
        << " (Kraken's 30-day volume, which sets the tier)\n";
    for (const auto& pair : fees.pairs) {
        out << "fee " << pair.symbol << ": maker="
            << (pair.maker ? FormatPercent(pair.maker->percent) : "as taker")
            << " taker=" << FormatPercent(pair.taker.percent);
        const auto& next = pair.taker;
        if (next.next_percent && next.next_volume) {
            out << "; next tier at " << next.next_volume->Normalized() << " "
                << fees.volume_asset << ": maker="
                << (pair.maker && pair.maker->next_percent
                        ? FormatPercent(*pair.maker->next_percent)
                        : "as taker")
                << " taker=" << FormatPercent(*next.next_percent);
        } else {
            out << "; lowest tier";
        }
        out << '\n';
    }
}

inline void PrintBackfillSummary(std::ostream& out,
                                 const db::OrderBackfill& b) {
    out << "backfilled orders: checked " << b.checked << " (" << b.kestrel
        << " kestrel, " << b.matched_runs << " matched to runs, " << b.external
        << " external)";
    if (b.from_run_orders > 0) {
        out << "; " << b.from_run_orders
            << (b.from_run_orders == 1 ? " fill" : " fills")
            << " copied from run_orders";
    }
    if (b.failed > 0) {
        out << "; " << b.failed << " failed";
    }
    out << '\n';
}

inline void PrintCheckFill(std::ostream& out, const types::Fill& f) {
    out << "  " << types::FormatIso8601(f.time) << " " << f.symbol << " "
        << types::ToString(f.side) << " " << f.quantity << " @ " << f.price
        << " fee=" << f.fee << " " << f.fee_asset << " order=" << f.order_id
        << " fill=" << f.fill_id << '\n';
}

inline void PrintCheckFills(std::ostream& out, std::string_view title,
                            const std::vector<types::Fill>& fills) {
    out << title << ": " << fills.size() << '\n';
    for (const auto& f : fills) {
        PrintCheckFill(out, f);
    }
}

// One differing field of a mismatched pair, as "1 (run) vs 2 (venue)".
inline std::string FormatMismatchField(const db::RunFillComparison::Mismatch& m,
                                       db::FillField field) {
    const auto both = [](const auto& run, const auto& venue) {
        std::ostringstream s;
        s << run << " (run) vs " << venue << " (venue)";
        return s.str();
    };
    switch (field) {
        case db::FillField::kSymbol:
            return both(m.run.symbol, m.venue.symbol);
        case db::FillField::kOrderId:
            return both(m.run.order_id, m.venue.order_id);
        case db::FillField::kSide:
            return both(types::ToString(m.run.side),
                        types::ToString(m.venue.side));
        case db::FillField::kQuantity:
            return both(m.run.quantity, m.venue.quantity);
        case db::FillField::kPrice:
            return both(m.run.price, m.venue.price);
        case db::FillField::kFee:
            return both(m.run.fee, m.venue.fee);
        case db::FillField::kFeeAsset:
            return both(m.run.fee_asset, m.venue.fee_asset);
    }
    return {};
}

}  // namespace detail

inline void PrintRunCheck(std::ostream& out, const db::RunFillCheck& check) {
    const auto& run = check.run;
    const auto& c = check.comparison;
    out << "run " << run.run_id << ": " << run.strategy << " on " << run.venue
        << ", " << types::FormatIso8601(run.started_at) << " .. "
        << (run.ended_at ? types::FormatIso8601(*run.ended_at)
                         : std::string("(no end: running, or died)"))
        << '\n';
    out << "fills recorded by the run: " << check.run_fills
        << "; account_fills of its orders: " << check.venue_fills << '\n';
    for (const types::Symbol& symbol : check.symbols) {
        const auto mark = check.synced_through.find(symbol);
        out << "account_fills on " << symbol << " synced through "
            << (mark == check.synced_through.end()
                    ? std::string("(never)")
                    : types::FormatIso8601(mark->second))
            << '\n';
    }
    out << "matched: " << c.matched << '\n';
    out << "mismatched: " << c.mismatched.size() << '\n';
    for (const auto& m : c.mismatched) {
        out << "  fill=" << m.run.fill_id << " order=" << m.run.order_id;
        for (std::size_t i = 0; i < m.fields.size(); ++i) {
            out << (i ? "; " : ": ") << db::ToString(m.fields[i]) << " "
                << detail::FormatMismatchField(m, m.fields[i]);
        }
        out << '\n';
    }
    detail::PrintCheckFills(
        out, "missed by the run (on the venue, not in the run's fills)",
        c.missed);
    detail::PrintCheckFills(
        out, "not on the venue (in the run's fills, not in account_fills)",
        c.not_on_venue);
    detail::PrintCheckFills(
        out,
        "not synced yet (in the run's fills, after its symbol's last sync)",
        c.unsynced);
    detail::PrintCheckFills(out, "after the run ended (not counted)",
                            c.after_end);
    if (!c.Clean()) {
        out << "the run's fills disagree with the venue's\n";
        return;
    }
    if (check.Verifiable()) {
        out << "the run's fills agree with the venue's\n";
        return;
    }
    const auto through = check.CheckedThrough();
    out << "the run's fills agree with the venue's as far as "
           "account_fills was synced, but not through the run's end: ";
    if (check.symbols.empty()) {
        if (!run.ended_at) {
            out << "the run has no end, and recorded no symbols";
        } else {
            out << "the run recorded no symbols to check";
        }
    } else if (!through) {
        out << "a symbol was never synced";
    } else if (run.ended_at && *through < *run.ended_at) {
        out << "fills from " << types::FormatIso8601(*through) << " to "
            << types::FormatIso8601(*run.ended_at) << " are not checked";
    } else if (run.ended_at) {
        out << "fills from " << types::FormatIso8601(*through)
            << " on are not checked";
    } else {
        out << "the run has no end, and fills from "
            << types::FormatIso8601(*through) << " on are not checked";
    }
    out << "; sync (account --store, live mode) and check again\n";
}

// Prints the check of run `run_id` and returns its exit code (kCheckClean,
// kCheckFailed or kCheckIncomplete). `synced_venue` and `synced_symbols` are
// what was just synced, if anything, to warn when they do not cover the run.
inline int RunAccountCheck(
    std::ostream& out, const AccountDeps& deps,
    const std::shared_ptr<db::Database>& database, std::int64_t run_id,
    std::string_view synced_venue = {},
    const std::vector<types::Symbol>& synced_symbols = {}) {
    auto check = deps.check_run ? deps.check_run(database, run_id)
                                : db::AccountFillStore(database).CheckRun(
                                      run_id);
    if (!check) {
        spdlog::error("checking run {}: {}", run_id, check.error().ToString());
        return kCheckFailed;
    }
    if (!synced_venue.empty()) {
        if (synced_venue != check->run.venue) {
            spdlog::warn(
                "run {} traded on {}, not on the configured {}: its "
                "account_fills were not synced here",
                run_id, check->run.venue, synced_venue);
        } else {
            std::set<types::Symbol> synced;
            for (const auto& raw : synced_symbols) {
                synced.insert(types::NormalizeSymbol(raw).value_or(raw));
            }
            for (const types::Symbol& symbol : check->symbols) {
                if (!synced.contains(
                        types::NormalizeSymbol(symbol).value_or(symbol))) {
                    spdlog::warn(
                        "run {} traded {}, which is not in [general] "
                        "symbols: it was not synced here",
                        run_id, symbol);
                }
            }
        }
    }
    PrintRunCheck(out, *check);
    if (!check->comparison.Clean()) {
        return kCheckFailed;
    }
    return check->Verifiable() ? kCheckClean : kCheckIncomplete;
}

inline bool RunAccountBackfill(
    std::ostream& out, const AccountDeps& deps, trading::TradingVenue& venue,
    const std::shared_ptr<db::Database>& database) {
    types::Result<db::OrderBackfill> backfilled = [&] {
        if (deps.backfill_orders) {
            return deps.backfill_orders(venue, database);
        }
        auto* binance = dynamic_cast<trading::BinanceUSTradingVenue*>(&venue);
        if (!binance) {
            return types::Result<db::OrderBackfill>(types::MakeError(
                types::ErrorCategory::kInvalidArgument,
                "account --backfill-orders needs a live binanceus venue"));
        }
        return db::BackfillAccountOrders(*binance, *database);
    }();
    if (!backfilled) {
        if (backfilled.error().category ==
            types::ErrorCategory::kInvalidArgument) {
            spdlog::error("{}", backfilled.error().message);
        } else {
            spdlog::error("backfilling orders: {}",
                          backfilled.error().ToString());
        }
        return false;
    }
    detail::PrintBackfillSummary(out, *backfilled);
    return backfilled->failed == 0;
}

inline int RunAccountCommand(const config::Configuration& config,
                             const AccountOptions& opts,
                             const AccountDeps& deps,
                             std::ostream& out = std::cout) {
    if (opts.store && config.GetMode() != config::Mode::kLive) {
        // A paper venue's fills are made up afresh by every process, so only a
        // live account's history is worth keeping.
        spdlog::error(
            "account --store needs mode = \"live\": a paper venue "
            "has no history to keep");
        return 2;
    }
    if (opts.backfill_orders) {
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
    bool can_store = opts.store;
    if (opts.store || opts.backfill_orders || opts.check_run) {
        auto opened = deps.open_database(config);
        if (!opened) {
            spdlog::error("database: {}", opened.error().ToString());
            return 1;
        }
        database = std::move(*opened);
    }
    // Alone, the check needs no venue: no credentials, and no private call to
    // share a Kraken key's nonces with a run going on.
    if (opts.check_run && !opts.store && !opts.backfill_orders &&
        opts.order_id.empty() && !opts.days_set) {
        return RunAccountCheck(out, deps, database, *opts.check_run);
    }

    auto components = deps.create_components(config);
    if (!components) {
        spdlog::error("startup: {}", components.error().ToString());
        return 1;
    }
    auto& venue = *components->venue;
    spdlog::info("provider={} mode={} venue={}",
                 config::ToString(config.GetProvider()),
                 config::ToString(config.GetMode()), venue.Name());
    if (opts.backfill_orders && !opts.store && opts.order_id.empty() &&
        !opts.days_set) {
        if (!RunAccountBackfill(out, deps, venue, database)) {
            return 1;
        }
        return opts.check_run
                   ? RunAccountCheck(out, deps, database, *opts.check_run)
                   : 0;
    }
    bool ok = true;

    if (auto balances = venue.GetBalances()) {
        for (const auto& b : *balances) {
            out << "balance " << b.asset << ": total=" << b.total
                << " available=" << b.available << " locked=" << b.locked
                << '\n';
        }
    } else {
        spdlog::error("balances: {}", balances.error().ToString());
        ok = false;
    }

    // Only Kraken's venue reads its fees from the account, for the [general]
    // symbols.
    auto* kraken = dynamic_cast<trading::KrakenTradingVenue*>(&venue);
    if (kraken && !config.GetSymbols().empty()) {
        if (auto fees = kraken->GetFees(config.GetSymbols())) {
            detail::PrintKrakenFees(out, *fees);
        } else {
            spdlog::error("fees: {}", fees.error().ToString());
            ok = false;
        }
    }

    if (auto positions = venue.GetPositions()) {
        if (positions->empty()) {
            out << "positions: none reported\n";
        }
        for (const auto& p : *positions) {
            out << "position " << p.symbol << ": qty=" << p.quantity
                << " avg=" << p.average_price << " realized=" << p.realized_pnl
                << '\n';
        }
    } else {
        spdlog::error("positions: {}", positions.error().ToString());
        ok = false;
    }

    if (auto open = venue.GetOpenOrders()) {
        out << "open orders: " << open->size() << '\n';
        for (const auto& o : *open) {
            detail::PrintAccountOrder(out, o);
        }
    } else {
        spdlog::error("open orders: {}", open.error().ToString());
        ok = false;
    }

    // With --store, one fetch serves both the listing and the sync: it starts
    // at the earlier of the two.
    const std::string venue_name(venue.Name());
    const auto since = types::Now() - std::chrono::days(opts.days);
    types::Timestamp fetch_from = since;
    if (can_store) {
        auto start = deps.sync_start
                         ? deps.sync_start(database, venue_name,
                                           config.GetSymbols(), since)
                         : db::SyncStart(db::AccountFillStore(database),
                                         venue_name, config.GetSymbols(),
                                         since);
        if (start) {
            fetch_from = std::min(fetch_from, *start);
        } else {
            spdlog::error("storing fills: {}", start.error().ToString());
            can_store = false;
            ok = false;
        }
    }
    // Every fill before this is in what GetFills returns.
    bool synced_ok = false;
    const types::Timestamp fetch_started = types::Now();
    if (auto fills = venue.GetFills(fetch_from)) {
        const auto shown = std::ranges::count_if(
            *fills, [&](const types::Fill& f) { return f.time >= since; });
        out << "fills since " << types::FormatIso8601(since) << ": " << shown
            << '\n';
        for (const auto& f : *fills) {
            if (f.time < since) {
                continue;
            }
            out << types::FormatIso8601(f.time) << " " << f.symbol << " "
                << types::ToString(f.side) << " " << f.quantity << " @ "
                << f.price << " fee=" << f.fee << " " << f.fee_asset << " "
                << (f.liquidity == types::Liquidity::kMaker ? "maker" : "taker")
                << " order=" << f.order_id << " fill=" << f.fill_id << '\n';
        }
        if (can_store) {
            auto stored = [&]() -> types::Result<std::size_t> {
                if (deps.save_and_mark) {
                    return deps.save_and_mark(database, venue_name,
                                              config.GetSymbols(), *fills,
                                              fetch_started);
                }
                db::AccountFillStore fill_store(database);
                auto saved = fill_store.Save(venue_name, *fills);
                if (saved) {
                    // Marked only once the fills are saved: a failed save must
                    // leave the next sync starting where this one did.
                    if (auto marked = fill_store.MarkSynced(
                            venue_name, config.GetSymbols(), fetch_started);
                        !marked) {
                        return std::unexpected(marked.error());
                    }
                }
                return saved;
            }();
            if (stored) {
                synced_ok = true;
                out << "stored fills: fetched " << fills->size() << " since "
                    << types::FormatIso8601(fetch_from) << ", " << *stored
                    << " new\n";
            } else {
                spdlog::error("storing fills: {}", stored.error().ToString());
                ok = false;
            }
        }
    } else {
        spdlog::error("fills: {}", fills.error().ToString());
        ok = false;
    }

    if (!opts.order_id.empty()) {
        if (auto order = venue.GetOrder(opts.order_id)) {
            detail::PrintAccountOrder(out, *order);
        } else {
            spdlog::error("order {}: {}", opts.order_id,
                          order.error().ToString());
            ok = false;
        }
    }
    if (opts.backfill_orders &&
        !RunAccountBackfill(out, deps, venue, database)) {
        ok = false;
    }
    const int checked =
        opts.check_run
            ? RunAccountCheck(out, deps, database, *opts.check_run,
                              synced_ok ? venue_name : std::string(),
                              config.GetSymbols())
            : kCheckClean;
    return ok ? checked : 1;
}

}  // namespace kestrel::app
