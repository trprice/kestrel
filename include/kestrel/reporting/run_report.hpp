#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/db/run_report.hpp"

namespace kestrel::reporting {

// P&L over a span in one quote currency.
struct PnlChange {
    types::Decimal realized;
    types::Decimal unrealized;
    types::Decimal Total() const { return realized + unrealized; }
};

using PnlChangeByQuote = std::map<std::string, PnlChange>;

// Since the run started, grouped by quote currency.
// - Paper runs start flat at t = 0 (realized = 0, unrealized = 0), so raw
//   `latest` is exact even when fills occur before `first_snapshot`.
// - Live runs subtract `first` from both `realized` and `unrealized`,
//   conserving `(r + u)_latest - (r + u)_first` from the first snapshot so
//   carried-in account positions never leak earlier gains, even if partially
//   sold before the first snapshot.
// Unset when `latest` is empty (or when a live run has no `first` baseline).
std::optional<PnlChangeByQuote> SinceStart(const db::ReportedRun& run);

// Over the day, grouped by quote currency: the change since the newest
// snapshot at or before the day began, or `SinceStart` when the run has no
// snapshot from before the day began.
std::optional<PnlChangeByQuote> OverTheDay(const db::ReportedRun& run);

// Signed P&L figure for `quote`: 2 decimal places for fiat and USD-pegged
// quote assets ("USD", "USDT", "USDC", ...), and 2 to 8 decimal places
// (trimming trailing zeros beyond 2) for non-fiat quote assets ("BTC",
// "ETH", ...).
std::string Money(const types::Decimal& amount,
                  std::string_view quote = "USD");

// Formats the report's lines without a header: a summary line, a line per run
// (going, ended in the day, stale — each ordered with `live` runs ahead of
// `paper` runs, then by `run_id`), a count of long-silent runs, and a legend.
// A stale run with a later run of the same strategy, venue, mode and symbols
// started after it went silent is marked as replaced by it. Account equity
// and balances are never shown.
std::vector<std::string> FormatRunReport(
    const std::vector<db::ReportedRun>& runs,
    const db::ReportOptions& options);

// The most a report message may take, header included. The Alerter posts at
// most 1900 bytes (Discord allows 2000 characters) and cuts what is longer.
// The 100 bytes between are slack for Alerter::SendNow's masking, which
// lengthens text only where it replaces a secret shorter than "<secret>";
// past that slack, the end of the message would be cut, never sent over
// Discord's limit.
inline constexpr std::size_t kMaxReportMessageBytes = 1800;

// What SplitReport may put in each message posted under `header`.
std::size_t ReportMessageBudget(std::string_view header);

// `lines` joined by newlines into messages of at most `max_bytes` each,
// never splitting a line; a line longer than a message's budget is cut
// UTF-8-safely (with "..." when room allows). With more than one message and
// enough room for part headers, each starts with "part i of n".
std::vector<std::string> SplitReport(const std::vector<std::string>& lines,
                                     std::size_t max_bytes);

}  // namespace kestrel::reporting
