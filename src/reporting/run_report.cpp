#include "kestrel/reporting/run_report.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <set>
#include <utility>

#include "kestrel/net/alerts.hpp"

namespace kestrel::reporting {

using db::PnlByQuote;
using db::PnlTotals;
using db::ReportedRun;
using db::ReportedSymbol;
using db::ReportOptions;
using db::RunState;
using types::Decimal;
using types::Timestamp;

namespace {

bool IsFiatQuote(std::string_view quote) {
    static constexpr std::array<std::string_view, 17> kFiatQuotes{
        "",      "USD",  "USDT", "USDC", "BUSD",  "PYUSD",
        "RLUSD", "USDG", "DAI",  "FDUSD", "EUR",  "EURC",
        "GBP",   "CAD",  "AUD",  "CHF",  "JPY"};
    return std::ranges::find(kFiatQuotes, quote) != kFiatQuotes.end();
}

PnlChangeByQuote DeltaPnl(const PnlByQuote& baseline,
                          const PnlByQuote& latest) {
    std::set<std::string> quotes;
    for (const auto& [quote, _] : latest) {
        quotes.insert(quote);
    }
    for (const auto& [quote, totals] : baseline) {
        if (!totals.realized.IsZero() || !totals.unrealized.IsZero()) {
            quotes.insert(quote);
        }
    }
    PnlChangeByQuote out;
    for (const std::string& quote : quotes) {
        const auto base_it = baseline.find(quote);
        const auto lat_it = latest.find(quote);
        const PnlTotals base =
            base_it != baseline.end() ? base_it->second : PnlTotals{};
        const PnlTotals lat =
            lat_it != latest.end() ? lat_it->second : PnlTotals{};
        out.emplace(quote, PnlChange{lat.realized - base.realized,
                                     lat.unrealized - base.unrealized});
    }
    return out;
}

std::string ShortTime(Timestamp time) {
    return std::format("{:%Y-%m-%d %H:%M}Z",
                       std::chrono::floor<std::chrono::minutes>(time));
}

std::string Age(Timestamp then, Timestamp now) {
    const auto age = now - then;
    if (age < std::chrono::hours(1)) {
        return std::to_string(
                   std::chrono::duration_cast<std::chrono::minutes>(age)
                       .count()) +
               " min";
    }
    if (age < std::chrono::hours(48)) {
        return std::to_string(
                   std::chrono::duration_cast<std::chrono::hours>(age)
                       .count()) +
               " h";
    }
    return std::to_string(
               std::chrono::duration_cast<std::chrono::days>(age).count()) +
           " d";
}

std::string Changes(const PnlChangeByQuote& changes) {
    const bool multi = changes.size() > 1;
    std::string out;
    for (const auto& [quote, change] : changes) {
        if (!out.empty()) {
            out += "; ";
        }
        out += Money(change.Total(), quote);
        if ((multi || !IsFiatQuote(quote)) && !quote.empty()) {
            out += ' ';
            out += quote;
        }
        out += " (r " + Money(change.realized, quote) + " u " +
               Money(change.unrealized, quote) + ")";
    }
    return out;
}

std::string Totals(const PnlChangeByQuote& changes) {
    const bool multi = changes.size() > 1;
    std::string out;
    for (const auto& [quote, change] : changes) {
        if (!out.empty()) {
            out += "; ";
        }
        out += Money(change.Total(), quote);
        if ((multi || !IsFiatQuote(quote)) && !quote.empty()) {
            out += ' ';
            out += quote;
        }
    }
    return out;
}

// The price change from `from` to `to`, as a signed percentage to 0.01%.
std::optional<std::string> PercentChange(const std::optional<Decimal>& from,
                                         const std::optional<Decimal>& to) {
    if (!from || !to || from->Sign() <= 0) {
        return std::nullopt;
    }
    const Decimal ratio =
        Decimal::Divide(*to - *from, *from, 6, types::Rounding::kNearest);
    const Decimal percent =
        (ratio * Decimal(100, 0)).Rescale(2, types::Rounding::kNearest);
    return (percent.Sign() > 0 ? "+" : "") + percent.ToString() + "%";
}

std::string Symbols(const ReportedRun& run) {
    std::string out;
    for (const ReportedSymbol& s : run.symbols) {
        out += (out.empty() ? "" : ",") + s.symbol;
    }
    return out;
}

// "#41 trend_ensemble BTC/USD (binanceus paper)", with ", continues #40"
// for a run on the saved paper account of an earlier one.
std::string Title(const ReportedRun& run) {
    std::string out = "#" + std::to_string(run.run_id) + " " + run.strategy;
    if (const auto symbols = Symbols(run); !symbols.empty()) {
        out += " " + symbols;
    }
    out += " (" + run.venue + " " + run.mode;
    // The same paper account: the P&L is of all of these runs.
    if (!run.continues.empty()) {
        out += ", continues #" + std::to_string(run.continues.back());
    }
    return out + ")";
}

// The position at the newest snapshot: "at end" for an ended run, since what
// the account did afterwards is not the run's; on a live run, what remains of
// what it held at its start is called out as carried in (another run's dust,
// say), since that quantity was not the run's doing.
std::string Position(const ReportedRun& run) {
    std::string out;
    for (const ReportedSymbol& s : run.symbols) {
        if (s.quantity.IsZero()) {
            continue;
        }
        out += out.empty() ? (run.ended ? "pos at end " : "pos ") : ", ";
        if (run.symbols.size() > 1) {
            out += s.symbol + " ";
        }
        out += s.quantity.Normalized().ToString();
        // `carried_in` is inferred from venue fill times against the local
        // first-snapshot time (skew in either direction can nudge an early
        // fill across that boundary) and clamped across snapshots in `db`;
        // still shown only when positive and at most the current holding.
        if (run.mode == "live" && s.carried_in && *s.carried_in > Decimal{} &&
            s.quantity > Decimal{}) {
            const Decimal& carried =
                *s.carried_in < s.quantity ? *s.carried_in : s.quantity;
            out += " (" + carried.Normalized().ToString() + " carried in)";
        }
    }
    if (out.empty()) {
        return run.ended ? "flat at end" : "flat";
    }
    return out;
}

// For a paper run: each pair's own price change over the day and since the
// run's first mark, for holding it instead. Aligned with `OverTheDay`: when
// the run has no snapshot from before the day began (`!run.day_start`), the
// day's figure uses `first_mark`; otherwise a missing `day_start_mark` prints
// "?", not a price that did not move.
std::string Held(const ReportedRun& run) {
    std::string out;
    for (const ReportedSymbol& s : run.symbols) {
        const auto since_start = PercentChange(s.first_mark, s.mark);
        if (!since_start) {
            continue;
        }
        const auto& day_baseline =
            s.day_start_mark || run.day_start ? s.day_start_mark : s.first_mark;
        const auto day = PercentChange(day_baseline, s.mark);
        out += out.empty() ? ", held " : "; ";
        if (run.symbols.size() > 1) {
            out += s.symbol + " ";
        }
        out += "day " + day.value_or("?") + " start " + *since_start;
    }
    return out;
}

std::string Fills(const ReportedRun& run) {
    const std::size_t total = run.buys + run.sells;
    if (total == 0) {
        return "no fills";
    }
    return std::to_string(total) + (total == 1 ? " fill" : " fills") + " (" +
           std::to_string(run.buys) + " buy " + std::to_string(run.sells) +
           " sell)";
}

std::string RunLine(const ReportedRun& run) {
    std::string out = Title(run);
    if (run.ended) {
        out += ", ended " + ShortTime(*run.ended);
    }
    const auto day = OverTheDay(run);
    const auto since_start = SinceStart(run);
    if (!day || !since_start) {
        return out + ": no P&L snapshot yet, " + Fills(run);
    }
    out += ": day " + Changes(*day) + ", start " + Changes(*since_start) +
           ", " + Fills(run) + ", " + Position(run);
    if (run.mode == "paper") {
        out += Held(run);
    }
    return out;
}

// Paper runs recorded before Dec 6 2026 have the paper venue's own name,
// "paper", for their venue; later ones the provider's. A stale old one is
// still matched with its restart on any provider.
bool SameVenue(const ReportedRun& later, const ReportedRun& stale) {
    return later.venue == stale.venue ||
           (stale.mode == "paper" && stale.venue == "paper");
}

// The newest later run of the same strategy, venue, mode and symbols that
// started after `stale` last showed it was alive: most likely its restart.
// Nothing for a run with no snapshot, whose symbols are unknown. The symbols
// are those of each run's newest snapshot, which holds only the symbols with
// a position or a mark (see RunRecorder), so a multi-symbol restart that has
// not yet priced all its symbols is not matched until it has.
std::optional<std::int64_t> ReplacedBy(const ReportedRun& stale,
                                       const std::vector<ReportedRun>& runs,
                                       const ReportOptions& options) {
    if (stale.symbols.empty()) {
        return std::nullopt;
    }
    std::optional<std::int64_t> newest;
    for (const ReportedRun& run : runs) {
        if (run.run_id > stale.run_id && run.strategy == stale.strategy &&
            SameVenue(run, stale) && run.mode == stale.mode &&
            run.started >= db::LastSeen(stale) &&
            Symbols(run) == Symbols(stale) &&
            db::ClassifyRun(run, options) != RunState::kForgotten) {
            newest = std::max(newest.value_or(run.run_id), run.run_id);
        }
    }
    return newest;
}

std::string StaleLine(const ReportedRun& run,
                      const std::vector<ReportedRun>& runs,
                      const ReportOptions& options) {
    std::string out = Title(run) + ": STALE, ";
    if (const auto replacement = ReplacedBy(run, runs, options)) {
        out += "replaced by #" + std::to_string(*replacement) + ", ";
    }
    if (!run.last_snapshot) {
        return out + "no P&L snapshot since it started " +
               ShortTime(run.started) + " (" +
               Age(run.started, options.now) + " ago)";
    }
    out += "no P&L snapshot since " + ShortTime(*run.last_snapshot) + " (" +
           Age(*run.last_snapshot, options.now) + " ago)";
    if (const auto since_start = SinceStart(run)) {
        out += ", start " + Totals(*since_start) + " then";
    }
    return out;
}

struct SectionCounts {
    std::size_t live = 0;
    std::size_t paper = 0;

    void Add(std::string_view mode) {
        if (mode == "live") {
            ++live;
        } else {
            ++paper;
        }
    }
    std::size_t Total() const { return live + paper; }
};

std::string FormatSectionCount(const SectionCounts& counts,
                               std::string_view label) {
    std::string out = std::to_string(counts.Total()) + " " + std::string(label);
    if (counts.live > 0 && counts.paper > 0) {
        out += " (" + std::to_string(counts.live) + " live, " +
               std::to_string(counts.paper) + " paper)";
    }
    return out;
}

std::string CutLine(std::string_view line, std::size_t budget) {
    if (line.size() <= budget) {
        return std::string(line);
    }
    static constexpr std::string_view kCut = "...";
    if (budget <= kCut.size()) {
        return std::string(net::TruncateUtf8(line, budget));
    }
    return std::string(net::TruncateUtf8(line, budget - kCut.size())) +
           std::string(kCut);
}

}  // namespace

std::optional<PnlChangeByQuote> SinceStart(const ReportedRun& run) {
    if (!run.latest || run.latest->empty()) {
        return std::nullopt;
    }
    if (run.mode == "paper") {
        PnlChangeByQuote out;
        for (const auto& [quote, totals] : *run.latest) {
            out.emplace(quote, PnlChange{totals.realized, totals.unrealized});
        }
        return out;
    }
    if (!run.first) {
        return std::nullopt;
    }
    return DeltaPnl(*run.first, *run.latest);
}

std::optional<PnlChangeByQuote> OverTheDay(const ReportedRun& run) {
    if (!run.latest || run.latest->empty()) {
        return std::nullopt;
    }
    if (!run.day_start) {
        return SinceStart(run);
    }
    return DeltaPnl(*run.day_start, *run.latest);
}

std::string Money(const Decimal& amount, std::string_view quote) {
    const int max_scale = IsFiatQuote(quote) ? 2 : 8;
    Decimal rounded =
        amount.Scale() > max_scale
            ? amount.Rescale(max_scale, types::Rounding::kNearest)
            : amount;
    if (!IsFiatQuote(quote)) {
        rounded = rounded.Normalized();
    }
    std::string text = rounded.ToString();
    if (rounded.Scale() == 0) {
        text += ".00";
    } else if (rounded.Scale() == 1) {
        text += '0';
    }
    return (rounded.Sign() > 0 ? "+" : "") + text;
}

std::vector<std::string> FormatRunReport(const std::vector<ReportedRun>& runs,
                                         const ReportOptions& options) {
    std::vector<const ReportedRun*> ordered;
    ordered.reserve(runs.size());
    for (const ReportedRun& run : runs) {
        ordered.push_back(&run);
    }
    // Real-money live runs come before paper runs in every section, then by
    // ascending run_id.
    std::ranges::stable_sort(
        ordered, [](const ReportedRun* a, const ReportedRun* b) {
            const bool a_live = a->mode == "live";
            const bool b_live = b->mode == "live";
            if (a_live != b_live) {
                return a_live;
            }
            return a->run_id < b->run_id;
        });

    std::vector<std::string> going;
    std::vector<std::string> ended;
    std::vector<std::string> stale;
    std::vector<std::int64_t> forgotten;
    SectionCounts going_counts;
    SectionCounts ended_counts;
    SectionCounts stale_counts;

    for (const ReportedRun* run : ordered) {
        switch (db::ClassifyRun(*run, options)) {
            case RunState::kGoing:
                going_counts.Add(run->mode);
                going.push_back(RunLine(*run));
                break;
            case RunState::kEnded:
                ended_counts.Add(run->mode);
                ended.push_back(RunLine(*run));
                break;
            case RunState::kStale:
                stale_counts.Add(run->mode);
                stale.push_back(StaleLine(*run, runs, options));
                break;
            case RunState::kForgotten:
                forgotten.push_back(run->run_id);
                break;
        }
    }

    std::vector<std::string> lines;
    const auto hours = options.day.count();
    std::string summary = std::to_string(hours) + " h to " +
                          ShortTime(options.now) + ": " +
                          FormatSectionCount(going_counts, "going");
    if (!ended.empty()) {
        summary += ", " + FormatSectionCount(ended_counts, "ended");
    }
    if (!stale.empty()) {
        summary += ", " + FormatSectionCount(stale_counts, "stale");
    }
    lines.push_back(std::move(summary));
    for (auto* group : {&going, &ended, &stale}) {
        std::ranges::move(*group, std::back_inserter(lines));
    }
    if (!forgotten.empty()) {
        constexpr std::size_t kListed = 20;
        std::string line = std::to_string(forgotten.size()) +
                           (forgotten.size() == 1 ? " run" : " runs") +
                           " never ended and silent over " +
                           std::to_string(options.forget_after.count()) +
                           " days:";
        for (std::size_t i = 0; i < forgotten.size() && i < kListed; ++i) {
            line += (i ? ", #" : " #") + std::to_string(forgotten[i]);
        }
        if (forgotten.size() > kListed) {
            line += ", ...";
        }
        lines.push_back(std::move(line));
    }
    if (!going.empty() || !ended.empty() || !stale.empty()) {
        lines.emplace_back(
            "r realized, u unrealized, in the quote currency; held: the "
            "pair's own price change (paper runs)");
    }
    return lines;
}

std::size_t ReportMessageBudget(std::string_view header) {
    const std::size_t overhead =
        net::FormatAlertMessage(header, {std::string()}).size();
    return kMaxReportMessageBytes > overhead
               ? kMaxReportMessageBytes - overhead
               : 0;
}

std::vector<std::string> SplitReport(const std::vector<std::string>& lines,
                                     std::size_t max_bytes) {
    if (lines.empty() || max_bytes == 0) {
        return {std::string()};
    }
    const auto pack = [&](std::size_t budget) {
        std::vector<std::string> messages;
        std::string current;
        bool has_line = false;
        for (const std::string& line : lines) {
            const std::string cut = CutLine(line, budget);
            if (has_line && current.size() + 1 + cut.size() > budget) {
                messages.push_back(std::move(current));
                current.clear();
                has_line = false;
            }
            if (has_line) {
                current += '\n';
            }
            current += cut;
            has_line = true;
        }
        if (has_line || messages.empty()) {
            messages.push_back(std::move(current));
        }
        return messages;
    };
    auto messages = pack(max_bytes);
    if (messages.size() <= 1) {
        return messages;
    }
    // Leave room for "part i of n\n" plus at least one 4-byte UTF-8 character
    // and "...". Converge if shrinking the body budget pushes the part count
    // into a wider decimal digit count; if `max_bytes` cannot fit both the
    // marker and content, return the unmarked chunks, which already fit.
    std::size_t marker = std::string_view("part 9999 of 9999\n").size();
    constexpr std::size_t kMinBodyBytes = 8;
    if (max_bytes < marker + kMinBodyBytes) {
        return messages;
    }
    auto repacked = pack(max_bytes - marker);
    while (true) {
        const std::size_t needed =
            ("part " + std::to_string(repacked.size()) + " of " +
             std::to_string(repacked.size()) + "\n")
                .size();
        if (needed <= marker) {
            break;
        }
        if (max_bytes < needed + kMinBodyBytes) {
            return messages;
        }
        marker = needed;
        repacked = pack(max_bytes - marker);
    }
    if (repacked.size() <= 1) {
        return messages;
    }
    const std::size_t n = repacked.size();
    for (std::size_t i = 0; i < n; ++i) {
        repacked[i] = "part " + std::to_string(i + 1) + " of " +
                      std::to_string(n) + "\n" + repacked[i];
    }
    return repacked;
}

}  // namespace kestrel::reporting
