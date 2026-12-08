#pragma once

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "kestrel/trading/order_recovery.hpp"
#include "kestrel/trading/trade_log.hpp"
#include "kestrel/trading/trading_venue.hpp"

namespace kestrel::testing {

// Records the orders a strategy places; every other call returns nothing.
class RecordingVenue : public trading::TradingVenue {
   public:
    explicit RecordingVenue(std::string name = "recording")
        : venue_name(std::move(name)) {}
    std::string venue_name;
    std::string_view Name() const override { return venue_name; }

    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override {
        ++attempts;
        if (reject_orders) {
            return types::MakeError(types::ErrorCategory::kRejected, "no");
        }
        if (reject_category) {
            return types::MakeError(*reject_category, "no");
        }
        if (reject_type && request.type == *reject_type) {
            return types::MakeError(
                reject_type_category.value_or(types::ErrorCategory::kRejected),
                "no");
        }
        if (place_error) {
            return std::unexpected(*place_error);
        }
        orders.push_back(request);
        if (ack_override) {
            return *ack_override;
        }
        return types::OrderAcknowledgement{
            "order-" + std::to_string(orders.size()), request.client_order_id,
            ack_state, types::FromEpochSeconds(0)};
    }
    // With `oco`, records the two legs in `orders` (the limit, then the
    // stop) and in `ocos`; without, not implemented (the default).
    types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& request) override {
        if (!oco) {
            return TradingVenue::PlaceOco(request);
        }
        ++attempts;
        if (oco_place_error) {
            return std::unexpected(*oco_place_error);
        }
        if (oco_error) {
            return types::MakeError(*oco_error, "no");
        }
        if (reject_orders) {
            return types::MakeError(types::ErrorCategory::kRejected, "no");
        }
        if (reject_category) {
            return types::MakeError(*reject_category, "no");
        }
        ocos.push_back(request);
        types::OrderRequest leg;
        leg.symbol = request.symbol;
        leg.side = request.side;
        leg.type = types::OrderType::kLimit;
        leg.quantity = request.quantity;
        leg.limit_price = request.limit_price;
        leg.post_only = true;
        orders.push_back(leg);
        leg.type = types::OrderType::kStop;
        leg.limit_price.reset();
        leg.stop_price = request.stop_price;
        leg.post_only = false;
        orders.push_back(leg);
        if (oco_ack_override) {
            return *oco_ack_override;
        }
        const auto ack = [&](std::size_t n, types::OrderState state) {
            return types::OrderAcknowledgement{"order-" + std::to_string(n), "",
                                               state,
                                               types::FromEpochSeconds(0)};
        };
        return types::OcoAcknowledgement{
            ack(orders.size() - 1, oco_limit_state.value_or(ack_state)),
            ack(orders.size(), ack_state)};
    }
    types::Result<trading::CancelOutcome> CancelOrder(
        const std::string& order_id) override {
        cancels.push_back(order_id);
        if (cancel_error) {
            return types::MakeError(*cancel_error, "cancel failed");
        }
        if (cancel_result) {
            return *cancel_result;
        }
        return types::MakeError(types::ErrorCategory::kNotFound, "none");
    }
    types::Result<std::vector<std::string>> CancelAll() override {
        ++cancel_all_calls;
        if (fail_cancel_all) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        return std::exchange(cancel_all_result, {});
    }
    types::Result<std::vector<types::OrderStatus>> GetOpenOrders() override {
        if (before_get_open_orders) {
            before_get_open_orders();
        }
        if (fail_reads || fail_open_orders) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        return open_orders;
    }
    using trading::TradingVenue::GetOrder;
    types::Result<types::OrderStatus> GetOrder(
        const std::string& order_id) override {
        ++get_order_calls;
        if (auto err = per_order_errors.find(order_id);
            err != per_order_errors.end()) {
            return types::MakeError(err->second, "lookup failed");
        }
        if (get_order_error) {
            return types::MakeError(*get_order_error, "lookup failed");
        }
        if (auto it = order_states.find(order_id); it != order_states.end()) {
            return it->second;
        }
        return types::MakeError(types::ErrorCategory::kNotFound, "unknown");
    }
    types::Result<std::vector<types::Fill>> GetFills(
        types::Timestamp since) override {
        ++get_fills_calls;
        last_fills_since = since;
        if (before_get_fills) {
            before_get_fills();
        }
        if (fail_fills) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        std::vector<types::Fill> out;
        std::copy_if(fills.begin(), fills.end(), std::back_inserter(out),
                     [&](const types::Fill& f) { return f.time >= since; });
        return out;
    }
    types::Result<std::vector<types::Position>> GetPositions() override {
        if (on_get_positions) {
            on_get_positions();
        }
        if (fail_reads) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        return positions;
    }
    types::Result<std::vector<types::Balance>> GetBalances() override {
        ++get_balances_calls;
        if (fail_balances) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        return balances;
    }
    // Without `pushes`, the venue has no push channel (the default).
    types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
        trading::ExecutionCallback callback) override {
        if (!pushes) {
            return TradingVenue::StreamExecutions(std::move(callback));
        }
        pushed = std::move(callback);
        if (pushes_live_on_subscribe) {
            pushed(trading::ExecutionUpdate{.live = true});
        }
        return std::unique_ptr<data::Subscription>(
            std::make_unique<PushSubscription>(*this));
    }
    bool HasSharedAccountFills() const override { return shared_account_fills; }
    bool ClosingPosition(const types::Symbol& symbol) const override {
        const types::Symbol norm =
            types::NormalizeSymbol(symbol).value_or(symbol);
        return closing_position || closing_symbols.contains(symbol) ||
               closing_symbols.contains(norm);
    }
    std::string ClientOrderIdPrefix() const override {
        return client_id_prefix;
    }
    std::optional<trading::PendingPlacement> LastPendingPlacement()
        const override {
        return trading::GetLastPendingPlacement(this);
    }
    types::Result<trading::PendingLookupResult> LookupPendingPlacement(
        const trading::PendingPlacement& pending) override {
        auto res = TradingVenue::LookupPendingPlacement(pending);
        if (!res || res->found.size() >= pending.legs.size() ||
            order_states.empty()) {
            return res;
        }
        if (get_order_error) {
            return types::MakeError(*get_order_error, "lookup failed");
        }
        std::unordered_set<std::string> used;
        for (const auto& s : res->found) {
            used.insert(s.order_id);
        }
        for (const auto& leg : pending.legs) {
            for (const auto& [oid, st] : order_states) {
                if (oid.empty() || used.contains(oid) ||
                    pending.known_before.contains(oid)) {
                    continue;
                }
                if (!leg.client_order_id.empty() &&
                    !st.client_order_id.empty()) {
                    if (st.client_order_id == leg.client_order_id &&
                        st.symbol == leg.request.symbol) {
                        res->found.push_back(st);
                        used.insert(oid);
                        break;
                    }
                    continue;
                }
                if (leg.client_order_id.empty() && st.client_order_id.empty() &&
                    trading::MatchesPendingOrder(st, leg.request,
                                                 pending.placed_at,
                                                 pending.known_before)) {
                    res->found.push_back(st);
                    used.insert(oid);
                    break;
                }
            }
        }
        return res;
    }

    // Pushes `update` as the venue would.
    void Push(const trading::ExecutionUpdate& update) { pushed(update); }

    // Set before the venue is shared with other threads.
    bool pushes = false;
    bool pushes_live_on_subscribe = true;
    bool pushes_live_false_on_stop = false;
    bool shared_account_fills = false;
    bool closing_position = false;
    std::set<types::Symbol> closing_symbols;
    std::string client_id_prefix;
    std::optional<types::Error> place_error;
    std::optional<types::OrderAcknowledgement> ack_override;
    std::optional<types::Error> oco_place_error;
    std::optional<types::OcoAcknowledgement> oco_ack_override;
    bool oco = false;                                  // supports PlaceOco
    std::optional<types::ErrorCategory> oco_error;     // refuse pairs with this
    std::optional<types::OrderState> oco_limit_state;  // else ack_state
    bool reject_orders = false;
    std::optional<types::ErrorCategory> reject_category;  // refuse with this
    std::optional<types::OrderType> reject_type;  // refuse orders of this type
    // How reject_type refuses (default kRejected), e.g. kTimeout for an
    // order of that type that gets no answer.
    std::optional<types::ErrorCategory> reject_type_category;
    types::OrderState ack_state = types::OrderState::kNew;
    bool fail_reads = false;  // positions and open orders
    bool fail_open_orders = false;
    // Atomic: a test may flip it while the runner's poller reads it.
    std::atomic<bool> fail_fills{false};
    bool fail_balances = false;
    // Called at the start of each GetPositions (to move a test clock on).
    std::function<void()> on_get_positions;
    bool fail_cancel_all = false;
    std::function<void()> before_get_fills;
    std::function<void()> before_get_open_orders;      // e.g. to hold a poll
    std::vector<std::string> cancel_all_result;  // returned once
    // What CancelOrder answers; without it, kNotFound.
    std::optional<types::Result<trading::CancelOutcome>> cancel_result;
    std::vector<std::string> cancels;  // CancelOrder's IDs, in order
    // CancelOrder fails with this, if set.
    std::optional<types::ErrorCategory> cancel_error;
    std::vector<types::Position> positions;
    std::vector<types::Balance> balances;
    std::vector<types::OrderStatus> open_orders;
    std::vector<types::Fill> fills;
    std::map<std::string, types::OrderStatus> order_states;  // GetOrder
    std::map<std::string, types::ErrorCategory> per_order_errors;
    // GetOrder fails with this, if set; otherwise an unknown ID is kNotFound.
    std::optional<types::ErrorCategory> get_order_error;

    int attempts = 0;
    int cancel_all_calls = 0;
    int get_order_calls = 0;
    int get_balances_calls = 0;
    std::atomic<int> get_fills_calls{0};
    // Atomic: the runner's poll thread and a risk gate on the strategy's
    // thread both call GetFills.
    std::atomic<types::Timestamp> last_fills_since{};
    std::vector<types::OrderRequest> orders;
    std::vector<types::OcoRequest> ocos;
    trading::ExecutionCallback pushed;
    std::atomic<int> push_stops{0};

   private:
    class PushSubscription : public data::Subscription {
       public:
        explicit PushSubscription(RecordingVenue& venue) : mVenue(venue) {}
        void Stop() override {
            if (!mStopped.exchange(true)) {
                if (mVenue.pushes_live_false_on_stop && mVenue.pushed) {
                    mVenue.pushed(trading::ExecutionUpdate{.live = false});
                }
                ++mVenue.push_stops;
            }
        }
        ~PushSubscription() override { Stop(); }

       private:
        RecordingVenue& mVenue;
        std::atomic<bool> mStopped{false};
    };
};

// Remembers what a run writes. The writes lock, so SnapshotCount can be polled
// from another thread while a Run() is going; read the vectors directly only
// once the run has ended.
class FakeTradeLog : public trading::TradeLog {
   public:
    std::optional<std::int64_t> RunId() const override { return run_id; }

    types::Result<void> WriteFills(
        std::span<const types::Fill> batch) override {
        std::lock_guard lock(mMutex);
        ++fill_writes;
        if (fail_fills) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        fills.insert(fills.end(), batch.begin(), batch.end());
        return {};
    }
    types::Result<void> WriteOrders(
        std::span<const types::RecordedOrder> batch) override {
        std::lock_guard lock(mMutex);
        ++order_writes;
        if (fail_orders) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        orders.insert(orders.end(), batch.begin(), batch.end());
        return {};
    }
    types::Result<void> WritePnl(
        types::Timestamp time, std::span<const trading::PnlRow> rows) override {
        std::lock_guard lock(mMutex);
        if (fail_pnl) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        snapshots.emplace_back(
            time, std::vector<trading::PnlRow>(rows.begin(), rows.end()));
        return {};
    }
    types::Result<void> WriteLatency(
        types::Timestamp start, types::Timestamp end,
        std::span<const types::EndpointLatency> rows) override {
        std::lock_guard lock(mMutex);
        if (fail_latency) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        latency.push_back(
            {start, end,
             std::vector<types::EndpointLatency>(rows.begin(), rows.end())});
        return {};
    }
    types::Result<void> WriteOrderLatency(
        types::Timestamp start, types::Timestamp end,
        std::span<const types::OrderLatency> rows) override {
        std::lock_guard lock(mMutex);
        if (fail_order_latency) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        order_latency.push_back(
            {start, end,
             std::vector<types::OrderLatency>(rows.begin(), rows.end())});
        return {};
    }
    types::Result<void> Finish(types::Timestamp time) override {
        std::lock_guard lock(mMutex);
        finished = time;
        return {};
    }
    std::size_t SnapshotCount() const {
        std::lock_guard lock(mMutex);
        return snapshots.size();
    }
    std::size_t OrderCount() const {
        std::lock_guard lock(mMutex);
        return orders.size();
    }

    std::optional<std::int64_t> run_id;
    bool fail_fills = false;
    bool fail_orders = false;
    bool fail_pnl = false;
    bool fail_latency = false;
    bool fail_order_latency = false;
    int fill_writes = 0;
    int order_writes = 0;
    std::vector<types::Fill> fills;
    std::vector<types::RecordedOrder> orders;
    std::vector<std::pair<types::Timestamp, std::vector<trading::PnlRow>>>
        snapshots;
    struct LatencyWindow {
        types::Timestamp start;
        types::Timestamp end;
        std::vector<types::EndpointLatency> rows;
    };
    struct OrderLatencyWindow {
        types::Timestamp start;
        types::Timestamp end;
        std::vector<types::OrderLatency> rows;
    };
    std::vector<LatencyWindow> latency;
    std::vector<OrderLatencyWindow> order_latency;
    std::optional<types::Timestamp> finished;

   private:
    mutable std::mutex mMutex;
};

}  // namespace kestrel::testing
