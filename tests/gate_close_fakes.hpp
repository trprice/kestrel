#pragma once

// Fakes for driving a risk gate's close of a position through the whole
// Runner stack: a data source the test feeds by hand, and a venue whose
// market sells can be filled in parts.

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kestrel/data/data_source.hpp"
#include "kestrel/trading/trading_venue.hpp"
#include "kestrel/types/market_hours.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace kestrel::testing {

// One-minute bars and quotes fed by the test through `bar_cb` and
// `quote_cb`; `history` is what GetBars serves for the warmup.
class GateCloseDataSource : public data::DataSource {
   public:
    class Sub : public data::Subscription {
       public:
        void Stop() override {}
    };

    explicit GateCloseDataSource(
        std::shared_ptr<const types::MarketHours> hours)
        : mHours(std::move(hours)) {}

    std::string_view Name() const override { return "gate-feed"; }
    std::shared_ptr<const types::MarketHours> Hours() const override {
        return mHours;
    }
    types::Result<std::vector<types::Bar>> GetBars(
        const types::Symbol&, types::Timeframe, types::Timestamp start,
        types::Timestamp end) override {
        std::vector<types::Bar> out;
        for (const auto& b : history) {
            if (b.open_time >= start &&
                b.open_time + std::chrono::minutes(1) <= end) {
                out.push_back(b);
            }
        }
        return out;
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamQuotes(
        const std::vector<std::string>&, data::QuoteCallback cb) override {
        quote_cb = std::move(cb);
        return std::make_unique<Sub>();
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamBars(
        const std::vector<std::string>&, types::Timeframe,
        data::BarCallback cb) override {
        bar_cb = std::move(cb);
        return std::make_unique<Sub>();
    }
    types::Result<types::SymbolInfo> GetSymbolInfo(
        const types::Symbol& symbol) override {
        return types::SymbolInfo{symbol, D("0.01"), D("0.01"), D("0.01"), {}};
    }

    std::vector<types::Bar> history;
    data::QuoteCallback quote_cb;
    data::BarCallback bar_cb;

   private:
    std::shared_ptr<const types::MarketHours> mHours;
};

// Margin/short-capable venue whose market sells can fill in controlled parts
// so a bar can arrive between fill 1 and fill 2 of a RiskGatedVenue close.
class StagedMarginVenue : public RecordingVenue {
   public:
    StagedMarginVenue() : RecordingVenue("staged-margin") {
        pushes = true;
        cancel_result.emplace(trading::CancelOutcome::kCancelled);
    }

    bool stage_market_sells = false;

    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& req) override {
        ++attempts;
        orders.push_back(req);
        const std::string id = "ord-" + std::to_string(orders.size());
        const types::Symbol norm =
            types::NormalizeSymbol(req.symbol).value_or(req.symbol);
        types::OrderStatus st;
        st.order_id = id;
        st.client_order_id = req.client_order_id;
        st.symbol = norm;
        st.side = req.side;
        st.type = req.type;
        st.quantity = req.quantity;
        st.stop_price = req.stop_price;
        st.limit_price = req.limit_price;
        st.created_time = clock ? clock() : types::FromEpochSeconds(0);

        if (req.type == types::OrderType::kMarket &&
            !(stage_market_sells && req.side == types::Side::kSell)) {
            st.state = types::OrderState::kFilled;
            st.filled_quantity = req.quantity;
            st.average_fill_price = fill_price;
            order_states[id] = st;
            ApplyFill(id, req.client_order_id, norm, req.side, req.quantity,
                      fill_price, types::OrderState::kFilled);
            return types::OrderAcknowledgement{id, req.client_order_id,
                                               types::OrderState::kFilled,
                                               st.created_time};
        }
        st.state = types::OrderState::kNew;
        order_states[id] = st;
        open_orders.push_back(st);
        return types::OrderAcknowledgement{id, req.client_order_id,
                                           types::OrderState::kNew,
                                           st.created_time};
    }

    types::Result<trading::CancelOutcome> CancelOrder(
        const std::string& order_id) override {
        cancels.push_back(order_id);
        std::erase_if(open_orders, [&](const types::OrderStatus& o) {
            return o.order_id == order_id;
        });
        auto it = order_states.find(order_id);
        if (it == order_states.end()) {
            return types::MakeError(types::ErrorCategory::kNotFound, "unknown");
        }
        if (it->second.state == types::OrderState::kFilled) {
            return trading::CancelOutcome::kAlreadyFilled;
        }
        if (!types::IsActive(it->second.state)) {
            return trading::CancelOutcome::kAlreadyClosed;
        }
        it->second.state = types::OrderState::kCancelled;
        if (pushed) {
            pushed(trading::ExecutionUpdate{.order = it->second});
        }
        return trading::CancelOutcome::kCancelled;
    }

    types::Result<std::vector<std::string>> CancelAll() override {
        ++cancel_all_calls;
        std::vector<std::string> ids;
        for (const auto& o : std::exchange(open_orders, {})) {
            ids.push_back(o.order_id);
            auto it = order_states.find(o.order_id);
            if (it != order_states.end() && types::IsActive(it->second.state)) {
                it->second.state = types::OrderState::kCancelled;
                if (pushed) {
                    pushed(trading::ExecutionUpdate{.order = it->second});
                }
            }
        }
        return ids;
    }

    void FillPart(const std::string& order_id, const types::Decimal& qty,
                  const types::Decimal& price) {
        auto& st = order_states.at(order_id);
        st.filled_quantity += qty;
        st.average_fill_price = price;
        st.state = st.filled_quantity >= st.quantity
                       ? types::OrderState::kFilled
                       : types::OrderState::kPartiallyFilled;
        for (auto& o : open_orders) {
            if (o.order_id == order_id) {
                o = st;
            }
        }
        if (st.state == types::OrderState::kFilled) {
            std::erase_if(open_orders, [&](const types::OrderStatus& o) {
                return o.order_id == order_id;
            });
        }
        ApplyFill(order_id, st.client_order_id, st.symbol, st.side, qty, price,
                  st.state);
    }

    types::Decimal HeldQuantity(const types::Symbol& sym) const {
        for (const auto& p : positions) {
            if (p.symbol == sym) {
                return p.quantity;
            }
        }
        return types::Decimal();
    }

    std::function<types::Timestamp()> clock;
    types::Decimal fill_price = D("100");

   private:
    void ApplyFill(const std::string& order_id, const std::string& client_id,
                   const types::Symbol& sym, types::Side side,
                   const types::Decimal& qty, const types::Decimal& price,
                   types::OrderState state_after) {
        bool found = false;
        for (auto& p : positions) {
            if (p.symbol == sym) {
                p.quantity += (side == types::Side::kBuy ? qty : -qty);
                if (p.quantity.Sign() > 0 && p.average_price.IsZero()) {
                    p.average_price = price;
                }
                found = true;
                break;
            }
        }
        if (!found) {
            positions.push_back(types::Position{
                sym, side == types::Side::kBuy ? qty : -qty, price, D("0")});
        }
        std::erase_if(positions, [](const types::Position& p) {
            return p.quantity.IsZero();
        });

        types::Fill f;
        f.fill_id = "fill-" + std::to_string(fills.size() + 1);
        f.order_id = order_id;
        f.client_order_id = client_id;
        f.symbol = sym;
        f.side = side;
        f.quantity = qty;
        f.price = price;
        f.time = clock ? clock() : types::FromEpochSeconds(0);
        fills.push_back(f);
        if (pushed) {
            pushed(trading::ExecutionUpdate{
                .fill = f, .order = order_states.at(order_id)});
        }
        (void)state_after;
    }
};

}  // namespace kestrel::testing
