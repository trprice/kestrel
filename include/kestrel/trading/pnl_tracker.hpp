#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kestrel/types/decimal.hpp"
#include "kestrel/types/orders.hpp"
#include "kestrel/types/symbol.hpp"

namespace kestrel::trading {

// Realized profit and loss worked out from fills alone, so it does not depend
// on what a venue reports in Position::realized_pnl (some venues drop a
// position, and its P&L, once it is closed).
//
// This is the one place P&L is calculated: PaperTradingVenue reports its
// positions from it and RiskGatedVenue measures its daily loss with it. The
// bookkeeping:
//   - average-cost basis: a buy raises the average price of what is held, a
//     sell realizes (price - average) on the quantity sold and leaves the
//     average unchanged;
//   - fees are realized when they are paid, buys included;
//   - a sell of more than is held realizes nothing on the excess, which has no
//     known cost basis.
// With shorts, the excess is sold short instead: the position goes negative at
// the sale's price (averaged with any short already open), a buy covers it,
// realizing (average - price) on the quantity covered, and a buy of more than
// is short goes long with the rest.
// Fees are valued in the quote asset: a fee in the symbol's base asset is
// converted at the fill price and taken off the coin held (on a buy, off what
// was bought; on a sell, off what remains, or added to the short), and any
// other fee asset (e.g. BNB) is converted using the latest market mark for
// <fee_asset>/<quote> (or inverse <quote>/<fee_asset>), raising a notice once
// per (symbol, fee_asset) pair and leaving the fee out when unpriced.
// Amounts are kept to 8 decimal places. Not thread-safe.
class PnlTracker {
   public:
    using PriceLookup =
        std::function<std::optional<types::Decimal>(const types::Symbol&)>;

    // Thread-safe deduplication set so two PnlTrackers in one run (risk gate
    // and run recorder) raise at most one Notice per (symbol, fee_asset) pair.
    struct UnpricedFeeNotices {
        std::mutex mutex;
        std::set<std::pair<types::Symbol, std::string>> seen;
        bool Claim(const types::Symbol& symbol, std::string_view fee_asset) {
            std::lock_guard lock(mutex);
            return seen.emplace(symbol, std::string(fee_asset)).second;
        }
    };

    PnlTracker() = default;
    explicit PnlTracker(bool shorts, std::string default_quote_asset = "USD")
        : mShorts(shorts),
          mDefaultQuoteAsset(std::move(default_quote_asset)) {}

    void SetDefaultQuoteAsset(std::string quote_asset) {
        mDefaultQuoteAsset = std::move(quote_asset);
    }

    // Records a market mark for `symbol` (e.g. "BNB/USDT") used when valuing
    // third-asset fees in the fill symbol's quote currency.
    void NotePrice(const types::Symbol& symbol, const types::Decimal& price);

    // Optional fallback consulted when a third-asset fee's pair has not been
    // recorded via NotePrice(). `notices`, when non-null, shares unpriced-fee
    // notice deduplication across trackers.
    void SetPriceLookup(
        PriceLookup lookup,
        std::shared_ptr<UnpricedFeeNotices> notices = nullptr) {
        mPriceLookup = std::move(lookup);
        if (notices) {
            mUnpricedFees = std::move(notices);
        }
    }

    void ShareUnpricedFeeNotices(std::shared_ptr<UnpricedFeeNotices> notices) {
        if (notices) {
            mUnpricedFees = std::move(notices);
        }
    }

    // Forgets everything and takes `positions` as the starting holdings, each
    // at its average price. Realized P&L restarts at zero.
    void Reset(const std::vector<types::Position>& positions);

    // As Reset, but each symbol goes on from its position's realized P&L.
    void Restore(const std::vector<types::Position>& positions);

    // Zeroes the realized P&L but keeps the cost basis, for a new day.
    void ResetRealized();

    // Adds `position` (a long) to what is held of its symbol at its average
    // price, realizing nothing: coins taken over, not bought. False, adding
    // nothing, if the quantity is not above zero or the symbol is held short.
    bool Add(const types::Position& position);

    // Applies a fill; each fill must be applied once.
    void Apply(const types::Fill& fill);

    // Summed over all symbols, so they should share a quote asset.
    types::Decimal Realized() const;
    types::Decimal Realized(const types::Symbol& symbol) const;
    types::Decimal Held(const types::Symbol& symbol) const;

    // Every symbol seen, flat ones included, as quantity held (negative when
    // short), average price of that quantity (zero when flat) and realized
    // P&L.
    std::vector<types::Position> Positions() const;

   private:
    struct Holding {
        types::Decimal quantity;
        types::Decimal average_price;
        types::Decimal realized;
    };

    types::Decimal FeeInQuote(const types::Fill& fill);
    std::optional<types::Decimal> MarkFor(const types::Symbol& symbol) const;

    std::map<types::Symbol, Holding> mHoldings;
    std::map<types::Symbol, types::Decimal> mPrices;
    PriceLookup mPriceLookup;
    bool mShorts = false;
    std::string mDefaultQuoteAsset = "USD";
    std::shared_ptr<UnpricedFeeNotices> mUnpricedFees =
        std::make_shared<UnpricedFeeNotices>();
};

// Unexplained wallet excess reconciled onto a symbol when wallet > replayed
// across that coin's symbols in ReconcileStartingPositions.
struct ReconciledExcess {
    types::Decimal history_quantity;
    types::Decimal excess_quantity;
    std::optional<types::Decimal> reference_price;
};

// Works out a live spot account's starting holdings and average-cost basis for
// `symbols` from the venue's stored `fills` (replayed oldest first by
// (time, length(fill_id), fill_id) through PnlTracker, with historical realized
// P&L zeroed) reconciled against the account's `balances` by base asset. Used
// for the recorder's P&L, and by the Runner as the risk gate's cost basis for
// what the strategy adopts at its start (RiskGatedVenue::AdoptPositions).
//   - A fill quoted in one of the symbols' base assets (a ZEC/BTC buy spends
//     BTC) takes the coins spent off that asset's replayed holdings at their
//     average cost; coins received that way, or bought on pairs outside
//     `symbols` (whose prices are in another quote currency), have no cost
//     basis in `symbols`' quote currency and are reconciled as excess below.
//   - wallet == replayed across `symbols`: keeps each symbol's replayed
//     quantity and average price;
//   - wallet > replayed across `symbols` (a transfer in, buys before the first
//     sync, or coins from pairs outside `symbols`): values the excess at
//     `reference_price(symbol)`, blends it into the symbol's quantity and
//     average price, and logs a warning (if no symbol for that base asset has
//     a positive reference price, the unpriced excess is left out of the
//     starting positions with a warning, so selling it realizes nothing rather
//     than a phantom gain); when `excess_by_symbol` is non-null, records the
//     target symbol's replayed quantity, unexplained excess and mark;
//   - wallet < replayed across `symbols` (a withdrawal, or an unsynced sale):
//     clamps `symbols` in order down to the wallet balance while keeping each
//     symbol's average price (zero when clamped to zero), and logs a warning.
// A difference worth less than 1 in the quote currency (exchange dust) is
// logged at info instead of as a warning; the values are the same.
// Pairs in `symbols` that share a base asset (e.g. ZEC/USD and ZEC/USDT) share
// one wallet balance, so it is never counted twice or warned about when their
// replayed holdings add up to it.
std::vector<types::Position> ReconcileStartingPositions(
    std::span<const types::Symbol> symbols, std::span<const types::Fill> fills,
    std::span<const types::Balance> balances,
    const std::function<std::optional<types::Decimal>(const types::Symbol&)>&
        reference_price = {},
    std::map<types::Symbol, ReconciledExcess>* excess_by_symbol = nullptr);

}  // namespace kestrel::trading
