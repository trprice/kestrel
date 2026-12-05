#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "kestrel/types/decimal.hpp"
#include "kestrel/types/error.hpp"
#include "kestrel/types/symbol.hpp"
#include "kestrel/types/time.hpp"

namespace kestrel::types {

enum class Side { kBuy, kSell };
enum class OrderType { kMarket, kLimit, kStop /* stop-market */ };
enum class TimeInForce { kGtc, kIoc, kFok, kDay };
enum class OrderState {
    kNew,
    kPartiallyFilled,
    kFilled,
    kCancelled,
    kRejected,
    kExpired
};
enum class Liquidity { kMaker, kTaker };

std::string_view ToString(Side);
std::string_view ToString(OrderType);
std::string_view ToString(TimeInForce);
std::string_view ToString(OrderState);

inline bool IsActive(OrderState s) {
    return s == OrderState::kNew || s == OrderState::kPartiallyFilled;
}

struct OrderRequest {
    Symbol symbol;
    Side side = Side::kBuy;
    OrderType type = OrderType::kMarket;
    Decimal quantity;                    // base-asset units
    std::optional<Decimal> limit_price;  // required for kLimit
    std::optional<Decimal> stop_price;   // required for kStop
    TimeInForce time_in_force = TimeInForce::kGtc;
    std::string client_order_id;  // caller-chosen, may be empty
    // Limit GTC orders only: refused with kWouldTake instead of taking
    // liquidity, so the order can only ever rest and fill as a maker.
    bool post_only = false;
};

struct OrderAcknowledgement {
    std::string order_id;  // the venue's ID
    std::string client_order_id;
    OrderState state = OrderState::kNew;
    Timestamp time;
};

// A one-cancels-other pair on one side and quantity: a limit order that only
// ever rests (like post_only) and a stop-market order. For a sell, the limit
// is above the market and the stop below it (a take-profit and a stop loss);
// for a buy, the other way round. Both are GTC.
struct OcoRequest {
    Symbol symbol;
    Side side = Side::kSell;
    Decimal quantity;  // base-asset units, for each leg
    Decimal limit_price;
    Decimal stop_price;
};

struct OcoAcknowledgement {
    OrderAcknowledgement limit;
    OrderAcknowledgement stop;
};

// An order Kestrel placed on a venue, stored in `run_orders` so account-wide
// fills that carry no client order ID (Binance.US myTrades) can be tied back
// to Kestrel and the run that placed them. `run_id` is unset for one-shot
// `kestrel_app order --confirm` orders and historical backfilled orders with
// no matching `runs` row.
struct RecordedOrder {
    std::string venue;
    std::string order_id;
    std::optional<std::int64_t> run_id;
    std::string client_order_id;
    Symbol symbol;
    Side side = Side::kBuy;
    OrderType type = OrderType::kMarket;
    Timestamp placed_at;
};

struct OrderStatus {
    std::string order_id;
    std::string client_order_id;
    // Shared by the legs of one OCO (Schwab's OCO parent orderId, Binance.US's
    // orderListId, the paper venue's pair); empty on a standalone order.
    std::string oco_id;
    Symbol symbol;
    Side side = Side::kBuy;
    OrderType type = OrderType::kMarket;
    TimeInForce time_in_force = TimeInForce::kGtc;
    Decimal quantity;  // after tick/lot rounding
    Decimal filled_quantity;
    std::optional<Decimal> limit_price;  // after tick rounding
    std::optional<Decimal> stop_price;
    std::optional<Decimal> average_fill_price;
    OrderState state = OrderState::kNew;
    Timestamp created_time;
    Timestamp updated_time;
    std::optional<std::string>
        reason;  // why rejected/cancelled/expired, if known
};

struct Fill {
    std::string fill_id;
    std::string order_id;
    std::string client_order_id;
    Symbol symbol;
    Side side = Side::kBuy;
    Decimal quantity;
    Decimal price;
    Decimal fee;
    std::string fee_asset;
    Liquidity liquidity = Liquidity::kTaker;
    Timestamp time;
};

struct Position {
    Symbol symbol;
    Decimal quantity;       // base-asset units held
    Decimal average_price;  // average entry price of the open quantity
    Decimal realized_pnl;   // in the quote asset, net of fees
};

// The account's stored fills up to `since`, from which a live spot run works
// out its starting cost basis (db::SyncAndLoadStartingFills,
// RunnerOptions::starting_fills).
struct StartingFills {
    Timestamp since;  // stamped after the sync; the cutoff of `fills`
    std::vector<Fill> fills;
};

// What one sync of the account's fills into `account_fills` did
// (db::SyncAccountFills, RunnerOptions::account_sync).
struct FillSync {
    Timestamp since;  // the earliest fill time fetched
    // Every fill before this is stored: when the fetch started, less
    // db::kLateFillMargin (the mark db::AccountFillStore::MarkSynced keeps).
    Timestamp through;
    std::size_t fetched = 0;
    std::size_t stored = 0;  // of those, new to the table
};

// A sync of `account_fills` (db::SyncAccountFills), accepting a stop token so
// a timed-out final sync or a stopping recorder can cut off remaining pages
// and batches; a 0-argument function is wrapped to ignore the token.
class AccountSync {
   public:
    AccountSync() = default;
    AccountSync(std::nullptr_t) {}

    template <typename F>
        requires (!std::same_as<std::remove_cvref_t<F>, AccountSync> &&
                  std::is_invocable_r_v<Result<FillSync>, std::decay_t<F>&,
                                        const std::stop_token&>)
    AccountSync(F&& fn) {
        if constexpr (requires { static_cast<bool>(fn); }) {
            if (!fn) {
                return;
            }
        }
        mFn = std::forward<F>(fn);
    }

    template <typename F>
        requires (!std::same_as<std::remove_cvref_t<F>, AccountSync> &&
                  !std::is_invocable_r_v<Result<FillSync>, std::decay_t<F>&,
                                         const std::stop_token&> &&
                  std::is_invocable_r_v<Result<FillSync>, std::decay_t<F>&>)
    AccountSync(F&& fn) {
        if constexpr (requires { static_cast<bool>(fn); }) {
            if (!fn) {
                return;
            }
        }
        mFn = [f = std::forward<F>(fn)](const std::stop_token&) mutable {
            return f();
        };
    }

    explicit operator bool() const noexcept { return static_cast<bool>(mFn); }

    Result<FillSync> operator()(const std::stop_token& stop = {}) const {
        return mFn(stop);
    }

   private:
    std::function<Result<FillSync>(const std::stop_token&)> mFn;
};

struct Balance {
    std::string asset;
    Decimal total;
    Decimal available;  // total minus locked
    Decimal locked;     // reserved by open orders
};

}  // namespace kestrel::types
