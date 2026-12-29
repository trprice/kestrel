#include "kestrel/trading/risk_gate.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <stdexcept>

#include "kestrel/util/json.hpp"
#include "kestrel/util/notice.hpp"

namespace kestrel::trading {

using types::Decimal;
using types::ErrorCategory;
using types::MakeError;
using types::Side;

namespace {

constexpr std::chrono::seconds kRateWindow{60};

std::unexpected<types::Error> Reject(const std::string& why) {
    return MakeError(ErrorCategory::kRejected, "risk: " + why);
}

std::chrono::sys_days DayOf(types::Timestamp t) {
    return std::chrono::floor<std::chrono::days>(t);
}

// How often one symbol may be closed.
constexpr std::chrono::minutes kCloseInterval{1};
// How often the venue is asked whether a close the gate placed still works,
// on the gate's own account (at each order it checks).
constexpr std::chrono::milliseconds kClosingCheckInterval{1000};
// How far back a fill read reaches when no fill has come for a while: the
// cursor follows the clock to this far behind it, allowing for a fill
// reported late. Otherwise each read reaches back to the last fill, which on
// Binance.US is one request a day of history.
constexpr std::chrono::hours kFillLookback{1};

// Remaining open quantity on `symbol` and `side`, counting the legs of one OCO
// (`oco_id`) once: only one leg can fill, so the larger remaining leg bounds
// what the pair can trade.
Decimal OpenSideQuantity(const types::Symbol& symbol,
                         const std::vector<types::OrderStatus>& open,
                         Side side) {
    Decimal total;
    std::map<std::string, Decimal> by_oco;
    for (const auto& order : open) {
        const types::Symbol norm =
            types::NormalizeSymbol(order.symbol).value_or(order.symbol);
        if (norm != symbol || order.side != side ||
            !types::IsActive(order.state)) {
            continue;
        }
        const Decimal remaining =
            std::max(Decimal(), order.quantity - order.filled_quantity);
        if (order.oco_id.empty()) {
            total += remaining;
        } else {
            auto& slot = by_oco[order.oco_id];
            slot = std::max(slot, remaining);
        }
    }
    for (const auto& [oco_id, qty] : by_oco) {
        (void)oco_id;
        total += qty;
    }
    return total;
}

// What `side` would hold of `symbol` if every open order of that side and
// `extra` filled: a buy's side is the long, held plus open buys; with
// shorts, a sell's side is the short, what is short plus open sells.
Decimal SideExposure(const types::Symbol& symbol, const Decimal& held,
                     const std::vector<types::OrderStatus>& open, Side side,
                     const Decimal& extra) {
    return (side == Side::kBuy ? held : -held) + extra +
           OpenSideQuantity(symbol, open, side);
}

}  // namespace

RiskGatedVenue::RiskGatedVenue(std::shared_ptr<TradingVenue> venue,
                               RiskLimits limits,
                               std::function<types::Timestamp()> clock,
                               std::shared_ptr<const types::MarketHours> hours)
    : RiskGatedVenue(std::move(venue), std::move(limits),
                     std::vector<SlotRiskConfig>{}, std::move(clock), hours) {}

RiskGatedVenue::RiskGatedVenue(
    std::shared_ptr<TradingVenue> venue, RiskLimits limits,
    std::vector<SlotRiskConfig> slots, std::function<types::Timestamp()> clock,
    const std::shared_ptr<const types::MarketHours>& hours)
    : mVenue(std::move(venue)),
      mLimits(std::move(limits)),
      mClock(clock ? std::move(clock)
                   : std::function<types::Timestamp()>(types::Now)),
      // The closes are market orders, which a live venue holds for the
      // regular session.
      mHours((hours ? hours : types::MarketHours::AlwaysOpen())->Regular()),
      mPnl(mLimits.shorts, mLimits.default_quote_asset) {
    mSlots.reserve(slots.size());
    for (std::size_t i = 0; i < slots.size(); ++i) {
        auto& cfg = slots[i];
        mSlots.push_back(SlotRiskState{});
        SlotRiskState& state = mSlots.back();
        state.label = std::move(cfg.label);
        state.overrides = std::move(cfg.overrides);
        std::set<types::Symbol> norm_allowed;
        for (const auto& sym : state.overrides.allowed_symbols) {
            norm_allowed.insert(types::NormalizeSymbol(sym).value_or(sym));
        }
        state.overrides.allowed_symbols = std::move(norm_allowed);
        for (const auto& sym : cfg.symbols) {
            types::Symbol norm = types::NormalizeSymbol(sym).value_or(sym);
            if (auto prev = mSymbolSlot.find(norm);
                prev != mSymbolSlot.end() && prev->second != i) {
                mSlots[prev->second].symbols.erase(norm);
            }
            state.symbols.insert(norm);
            mSymbolSlot[std::move(norm)] = i;
        }
    }
    const auto has_counting = [](const RiskLimits& lim) {
        return lim.max_daily_loss || lim.max_consecutive_losses ||
               lim.max_drawdown || lim.max_drawdown_close ||
               lim.max_loss_per_position;
    };
    const auto has_price_watch = [](const RiskLimits& lim) {
        return lim.max_drawdown || lim.max_drawdown_close ||
               lim.max_loss_per_position;
    };
    mHasLossCounting =
        has_counting(mLimits) ||
        std::ranges::any_of(mSlots, [&](const SlotRiskState& s) {
            return !s.symbols.empty() && has_counting(s.overrides);
        });
    mHasPriceWatch =
        has_price_watch(mLimits) ||
        std::ranges::any_of(mSlots, [&](const SlotRiskState& s) {
            return !s.symbols.empty() && has_price_watch(s.overrides);
        });
    mHasPositionLossLimit =
        mLimits.max_loss_per_position ||
        std::ranges::any_of(mSlots, [](const SlotRiskState& s) {
            return !s.symbols.empty() &&
                   s.overrides.max_loss_per_position.has_value();
        });
    mHasMaxQuoteAge =
        mLimits.max_quote_age ||
        std::ranges::any_of(mSlots, [](const SlotRiskState& s) {
            return !s.symbols.empty() &&
                   s.overrides.max_quote_age.has_value();
        });
    mPnl.SetPriceLookup([this](const types::Symbol& symbol) {
        return FeePriceFor(symbol, mCatchUpNow);
    });
}

const RiskGatedVenue::SlotRiskState* RiskGatedVenue::FindSlot(
    const types::Symbol& norm) const {
    const auto it = mSymbolSlot.find(norm);
    return it != mSymbolSlot.end() ? &mSlots[it->second] : nullptr;
}

RiskGatedVenue::SlotRiskState* RiskGatedVenue::FindSlot(
    const types::Symbol& norm) {
    const auto it = mSymbolSlot.find(norm);
    return it != mSymbolSlot.end() ? &mSlots[it->second] : nullptr;
}

std::optional<Decimal> RiskGatedVenue::MaxOrderNotionalFor(
    const types::Symbol& norm) const {
    if (const auto* slot = FindSlot(norm);
        slot && slot->overrides.max_order_notional) {
        return slot->overrides.max_order_notional;
    }
    return mLimits.max_order_notional;
}

std::optional<Decimal> RiskGatedVenue::MaxPositionNotionalFor(
    const types::Symbol& norm) const {
    if (const auto* slot = FindSlot(norm);
        slot && slot->overrides.max_position_notional) {
        return slot->overrides.max_position_notional;
    }
    return mLimits.max_position_notional;
}

std::optional<Decimal> RiskGatedVenue::MaxLossPerPositionFor(
    const types::Symbol& norm) const {
    if (const auto* slot = FindSlot(norm);
        slot && slot->overrides.max_loss_per_position) {
        return slot->overrides.max_loss_per_position;
    }
    return mLimits.max_loss_per_position;
}

std::optional<std::chrono::milliseconds> RiskGatedVenue::MaxPriceAgeFor(
    const types::Symbol& norm) const {
    if (const auto* slot = FindSlot(norm);
        slot && slot->overrides.max_price_age) {
        return slot->overrides.max_price_age;
    }
    return mLimits.max_price_age;
}

std::optional<std::chrono::milliseconds> RiskGatedVenue::MaxQuoteAgeFor(
    const types::Symbol& symbol) const {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    if (const auto* slot = FindSlot(norm);
        slot && slot->overrides.max_quote_age) {
        return slot->overrides.max_quote_age;
    }
    return mLimits.max_quote_age;
}

void RiskGatedVenue::NoteReferencePrice(const types::Symbol& symbol,
                                        const Decimal& price) {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    const types::Timestamp now = mClock();
    {
        std::lock_guard lock(mPriceMutex);
        mPrices[norm] = ReferencePrice{price, now};
    }
    if (!mHasPriceWatch) {
        return;
    }
    // An order being placed measures the losses itself; prices keep coming.
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock || now - mLastWatch < mLimits.watch_interval) {
        return;
    }
    WatchSafely(now);
}

void RiskGatedVenue::SendPendingClose() {
    if (!mLimits.max_drawdown_close) {
        return;
    }
    // A watch or an order that holds the lock sends it; failing that, the
    // next call does.
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock) {
        return;
    }
    const types::Timestamp now = mClock();
    if (mPendingDrawdownClose && mHours.IsOpen(now)) {
        WatchSafely(now);
    }
}

void RiskGatedVenue::WatchSafely(types::Timestamp now) {
    mLastWatch = now;
    // On the quote thread or the Runner's: a Decimal overflow must not
    // unwind into the feed or the run.
    types::Result<void> watched;
    try {
        watched = Watch(now);
    } catch (const std::exception& e) {
        watched = types::MakeError(types::ErrorCategory::kInternal, e.what());
    }
    if (!watched && !mWatchFailing) {
        spdlog::warn("risk: could not measure the losses: {}",
                     watched.error().ToString());
    } else if (watched && mWatchFailing) {
        spdlog::info("risk: measuring the losses again");
    }
    mWatchFailing = !watched;
}

void RiskGatedVenue::SetQuotesStale(const types::Symbol& symbol, bool stale) {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    std::lock_guard lock(mPriceMutex);
    if (stale) {
        mStaleQuotes.insert(norm);
    } else {
        mStaleQuotes.erase(norm);
    }
}

void RiskGatedVenue::SetSymbolInfo(
    std::function<types::Result<types::SymbolInfo>(const types::Symbol&)>
        info) {
    std::lock_guard lock(mPriceMutex);
    mSymbolInfo = std::move(info);
}

void RiskGatedVenue::SetFeePriceLookup(
    std::function<std::optional<types::Decimal>(const types::Symbol&)> lookup,
    std::shared_ptr<PnlTracker::UnpricedFeeNotices> notices) {
    if (notices) {
        std::lock_guard lock(mMutex);
        mPnl.ShareUnpricedFeeNotices(std::move(notices));
    }
    std::lock_guard lock(mPriceMutex);
    mFeePriceLookup = std::move(lookup);
}

void RiskGatedVenue::SetCloseCallback(CloseOrderCallback callback) {
    std::lock_guard lock(mPriceMutex);
    mOnCloseOrder = std::move(callback);
}

void RiskGatedVenue::ResetBaseline(
    const std::vector<types::Position>& positions, types::Timestamp since,
    std::span<const std::string> seen_fill_ids,
    std::chrono::milliseconds lead) {
    std::vector<types::Position> filtered;
    filtered.reserve(positions.size());
    for (const auto& position : positions) {
        const types::Symbol norm =
            types::NormalizeSymbol(position.symbol).value_or(position.symbol);
        std::optional<Decimal> price = ReferencePriceFor(norm, since);
        if (!price && position.average_price.Sign() > 0) {
            price = position.average_price;
        }
        if (position.quantity.Sign() > 0 &&
            IsDustLocked(norm, position.quantity, price)) {
            continue;
        }
        filtered.push_back(position);
    }
    mPnl.Reset(filtered);
    mDay = DayOf(since);
    mCountStart = since;
    mCountLead = std::max(lead, std::chrono::milliseconds::zero());
    mFillCursor = since - mCountLead;
    mSeenFills.clear();
    for (const std::string& id : seen_fill_ids) {
        if (!id.empty()) {
            mSeenFills.emplace(id, since);
        }
    }
    mConsecutiveLosses = 0;
    for (auto& slot : mSlots) {
        slot.consecutive_losses = 0;
        slot.loss_notice_day.reset();
        slot.orders_notice_day.reset();
    }
    mTotalRealized = Decimal();
    mPeakEquity = Decimal();
    mClosing.clear();
    mCloseFills.clear();
    mDrawdownNoticed = false;
    mCounting = true;
}

types::Result<void> RiskGatedVenue::StartLossCount() {
    auto positions = mVenue->GetPositions();
    if (!positions) {
        return std::unexpected(positions.error());
    }
    ResetBaseline(*positions, mClock(), {}, {});
    return {};
}

types::Result<void> RiskGatedVenue::ResetDailyBaseline() {
    std::lock_guard lock(mMutex);
    return StartLossCount();
}

void RiskGatedVenue::ResetDailyBaseline(
    const std::vector<types::Position>& positions, types::Timestamp since,
    std::span<const std::string> seen_fill_ids,
    std::chrono::milliseconds lead) {
    std::lock_guard lock(mMutex);
    ResetBaseline(positions, since, seen_fill_ids, lead);
}

std::string RiskGatedVenue::SaveCounters() const {
    std::lock_guard lock(mMutex);
    const auto day = [](std::chrono::sys_days d) {
        return d.time_since_epoch().count();
    };
    nlohmann::json json = {
        {"day", day(mDay)},
        {"consecutive_losses", mConsecutiveLosses},
        {"total_realized", mTotalRealized.ToString()},
        {"peak_equity", mPeakEquity.ToString()},
        {"orders_today", mOrdersToday},
        {"order_day", day(mOrderDay)},
        {"halted", mHalted.load()},
        {"counted_to", types::ToEpochMillis(mFillCursor)},
        {"counted", nlohmann::json::array()},
        {"positions", nlohmann::json::array()},
        {"stopped", nlohmann::json::object()},
        {"slots", nlohmann::json::object()},
    };
    if (mPendingDrawdownClose) {
        json["close_at_open"] = *mPendingDrawdownClose;
    }
    for (const auto& [id, time] : mSeenFills) {
        json["counted"].push_back(id);
    }
    for (const auto& position : mPnl.Positions()) {
        json["positions"].push_back(
            {{"symbol", position.symbol},
             {"quantity", position.quantity.ToString()},
             {"average_price", position.average_price.ToString()},
             {"realized", position.realized_pnl.ToString()}});
    }
    for (const auto& [symbol, stopped] : mStopped) {
        json["stopped"][symbol] = day(stopped);
    }
    for (const auto& slot : mSlots) {
        json["slots"][slot.label] = {
            {"consecutive_losses", slot.consecutive_losses},
            {"orders_today", slot.orders_today},
            {"order_day", day(slot.order_day)}};
    }
    return json.dump();
}

types::Result<void> RiskGatedVenue::ResumeCounters(
    std::string_view saved, const std::vector<types::Position>& positions,
    std::span<const types::Fill> recent_fills) {
    auto json = util::ParseJson(saved);
    if (!json) {
        return std::unexpected(json.error());
    }
    // Read whole before any of it is taken: a state half read is worse than
    // none.
    const auto day = [](const nlohmann::json& value) {
        return std::chrono::sys_days(
            std::chrono::days(value.get<std::int64_t>()));
    };
    const auto decimal = [](const nlohmann::json& value) {
        auto parsed = util::JsonDecimal(value);
        if (!parsed) {
            throw std::invalid_argument(parsed.error().message);
        }
        return *parsed;
    };
    struct Slot {
        std::size_t consecutive_losses = 0;
        std::size_t orders_today = 0;
        std::chrono::sys_days order_day{};
    };
    std::chrono::sys_days count_day;
    std::chrono::sys_days order_day;
    std::size_t losses = 0;
    std::size_t orders_today = 0;
    Decimal total_realized;
    Decimal peak_equity;
    bool halted = false;
    std::optional<std::string> close_at_open;
    types::Timestamp counted_to;
    std::set<std::string> counted;
    std::vector<types::Position> held;
    std::map<types::Symbol, std::chrono::sys_days> stopped;
    std::map<std::string, Slot> slots;
    try {
        count_day = day(json->at("day"));
        order_day = day(json->at("order_day"));
        losses = json->at("consecutive_losses").get<std::size_t>();
        orders_today = json->at("orders_today").get<std::size_t>();
        total_realized = decimal(json->at("total_realized"));
        peak_equity = decimal(json->at("peak_equity"));
        halted = json->at("halted").get<bool>();
        if (json->contains("close_at_open")) {
            close_at_open = json->at("close_at_open").get<std::string>();
        }
        counted_to =
            types::FromEpochMillis(json->at("counted_to").get<std::int64_t>());
        for (const auto& id : json->at("counted")) {
            counted.insert(id.get<std::string>());
        }
        for (const auto& p : json->at("positions")) {
            held.push_back(
                {p.at("symbol").get<std::string>(), decimal(p.at("quantity")),
                 decimal(p.at("average_price")), decimal(p.at("realized"))});
        }
        for (const auto& [symbol, value] : json->at("stopped").items()) {
            stopped[symbol] = day(value);
        }
        for (const auto& [label, value] : json->at("slots").items()) {
            slots[label] =
                Slot{value.at("consecutive_losses").get<std::size_t>(),
                     value.at("orders_today").get<std::size_t>(),
                     day(value.at("order_day"))};
        }
    } catch (const std::exception& e) {
        return MakeError(ErrorCategory::kParse,
                         std::string("the saved risk counters: ") + e.what());
    }

    std::lock_guard lock(mMutex);
    mPnl.Restore(held);
    mDay = count_day;
    mConsecutiveLosses = losses;
    mTotalRealized = total_realized;
    mPeakEquity = peak_equity;
    mOrdersToday = orders_today;
    mOrderDay = order_day;
    mStopped = std::move(stopped);
    mPendingDrawdownClose = std::move(close_at_open);
    for (auto& slot : mSlots) {
        if (const auto it = slots.find(slot.label); it != slots.end()) {
            slot.consecutive_losses = it->second.consecutive_losses;
            slot.orders_today = it->second.orders_today;
            slot.order_day = it->second.order_day;
        }
    }
    mCatchUpNow = mClock();
    for (const auto& fill : recent_fills) {
        if (fill.time >= counted_to && !counted.contains(fill.fill_id)) {
            CountFill(fill);
        }
        // Counted now, one way or the other: SaveCounters must say so, or the
        // restart after this one would count it again.
        mSeenFills.emplace(fill.fill_id, fill.time);
    }
    // The account is what counts. The two differ only if the counters were
    // not being kept (no loss limit until now) or fell far behind it.
    std::map<types::Symbol, types::Position> actual;
    for (const auto& position : positions) {
        actual[position.symbol] = position;
    }
    std::vector<types::Position> taken = mPnl.Positions();
    bool differs = false;
    for (auto& position : taken) {
        const auto it = actual.find(position.symbol);
        const Decimal quantity =
            it == actual.end() ? Decimal() : it->second.quantity;
        differs = differs || quantity != position.quantity;
        position.quantity = quantity;
        position.average_price =
            it == actual.end() ? Decimal() : it->second.average_price;
        actual.erase(position.symbol);
    }
    for (auto& [symbol, position] : actual) {
        differs = differs || position.quantity.Sign() != 0;
        position.realized_pnl = Decimal();
        taken.push_back(position);
    }
    if (differs) {
        if (mHasLossCounting) {
            spdlog::warn(
                "risk: the saved counters are behind the account; its "
                "positions are used, and losses since they were saved are not "
                "counted");
        }
        mPnl.Restore(taken);
    }
    if (halted) {
        mHalted = true;
        mDrawdownNoticed = true;
        util::Notice(
            "risk: trading was halted before the restart and still is");
    }
    return {};
}

types::Result<void> RiskGatedVenue::AdoptPositions(
    const std::vector<types::Position>& positions) {
    std::lock_guard lock(mMutex);
    if (!mCounting) {
        if (auto started = StartLossCount(); !started) {
            return started;
        }
    }
    const types::Timestamp now = mClock();
    for (const auto& position : positions) {
        types::Position adopted = position;
        adopted.symbol =
            types::NormalizeSymbol(position.symbol).value_or(position.symbol);
        adopted.realized_pnl = Decimal();
        if (adopted.quantity.Sign() <= 0) {
            continue;
        }
        std::optional<Decimal> price = ReferencePriceFor(adopted.symbol, now);
        if (!price && adopted.average_price.Sign() > 0) {
            price = adopted.average_price;
        }
        if (IsDustLocked(adopted.symbol, adopted.quantity, price)) {
            continue;
        }
        if (!mPnl.Add(adopted)) {
            spdlog::warn("risk: not counting {} {} taken over at the start: "
                         "the loss count holds it short",
                         adopted.quantity.ToString(), adopted.symbol);
        } else {
            mClosing.erase(adopted.symbol);
            mCloseFills.erase(adopted.symbol);
        }
    }
    return {};
}

types::Result<std::vector<std::string>> RiskGatedVenue::Halt(
    const std::string& reason) {
    mHalted = true;
    util::Notice("risk: trading halted: " + reason);
    auto cancelled = mVenue->CancelAll();

    // An order already inside PlaceOrder read the flag before it was set and
    // can still land after the cancel above. PlaceOrder holds the order lock
    // from its checks to the venue call, so once the lock is ours that order
    // has landed, and any later one sees the halt. Cancel again to catch it.
    {
        std::lock_guard lock(mMutex);
    }
    auto recancelled = mVenue->CancelAll();

    if (!recancelled) {
        return recancelled;
    }
    if (cancelled) {
        recancelled->insert(recancelled->begin(), cancelled->begin(),
                            cancelled->end());
    }
    return recancelled;
}

void RiskGatedVenue::HaltSymbolLocked(const types::Symbol& symbol,
                                      const std::string& reason) {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    if (mHaltedSymbols.try_emplace(norm, reason).second) {
        util::Notice("risk: symbol " + norm + " halted: " + reason);
    }
}

void RiskGatedVenue::HaltSymbol(const types::Symbol& symbol,
                                const std::string& reason) {
    std::lock_guard lock(mMutex);
    HaltSymbolLocked(symbol, reason);
}

bool RiskGatedVenue::IsSymbolHalted(const types::Symbol& symbol) const {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    std::lock_guard lock(mMutex);
    return mHaltedSymbols.contains(norm);
}

void RiskGatedVenue::HoldEntryLocked(const types::Symbol& symbol,
                                     std::uint64_t placement_id,
                                     const std::string& reason) {
    if (placement_id == 0) {
        return;
    }
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    auto& ids = mHeldEntries[norm];
    const bool first = ids.empty();
    ids.insert(placement_id);
    if (first) {
        util::Notice("risk: holding new entries in " + norm +
                     " until unanswered order settles: " + reason);
    }
}

bool RiskGatedVenue::IsEntryHeld(const types::Symbol& symbol) const {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    std::lock_guard lock(mMutex);
    const auto it = mHeldEntries.find(norm);
    return it != mHeldEntries.end() && !it->second.empty();
}

void RiskGatedVenue::ReleaseEntryHold(const types::Symbol& symbol,
                                      std::uint64_t placement_id) {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    std::lock_guard lock(mMutex);
    auto it = mHeldEntries.find(norm);
    if (it == mHeldEntries.end()) {
        return;
    }
    if (placement_id == 0) {
        mHeldEntries.erase(it);
        return;
    }
    it->second.erase(placement_id);
    if (it->second.empty()) {
        mHeldEntries.erase(it);
    }
}

void RiskGatedVenue::NewDay(std::chrono::sys_days day) {
    mPnl.ResetRealized();
    mConsecutiveLosses = 0;
    for (auto& slot : mSlots) {
        slot.consecutive_losses = 0;
    }
    mDay = day;
}

std::optional<Decimal> RiskGatedVenue::Unrealized(types::Timestamp now) const {
    Decimal total;
    for (const auto& position : mPnl.Positions()) {
        if (position.quantity.Sign() == 0) {
            continue;
        }
        const auto price = ReferencePriceFor(position.symbol, now);
        if (!price) {
            if (position.quantity.Sign() > 0 &&
                IsDustLocked(position.symbol, position.quantity,
                             std::nullopt)) {
                continue;
            }
            return std::nullopt;
        }
        if (position.quantity.Sign() > 0 &&
            IsDustLocked(position.symbol, position.quantity, price)) {
            continue;
        }
        total += position.quantity * (*price - position.average_price);
    }
    return total;
}

types::Result<void> RiskGatedVenue::CatchUpFills(types::Timestamp now) {
    mCatchUpNow = now;
    if (!mCounting) {
        if (auto started = StartLossCount(); !started) {
            return std::unexpected(started.error());
        }
    }
    auto fills = mVenue->GetFills(mFillCursor);
    if (!fills) {
        return std::unexpected(fills.error());
    }
    std::stable_sort(fills->begin(), fills->end(),
                     [](const types::Fill& a, const types::Fill& b) {
                         return a.time < b.time;
                     });
    std::optional<types::Timestamp> earliest_unverified;
    for (const types::Fill& fill : *fills) {
        if (mSeenFills.contains(fill.fill_id)) {
            continue;
        }
        if (fill.price.Sign() <= 0 || fill.quantity.Sign() < 0 ||
            fill.fee.Sign() < 0) {
            if (!fill.fill_id.empty()) {
                mSeenFills.emplace(fill.fill_id, fill.time);
            }
            spdlog::error(
                "risk: ignoring fill '{}' on {} with impossible values "
                "(price={}, quantity={}, fee={})",
                fill.fill_id, fill.symbol, fill.price.ToString(),
                fill.quantity.ToString(), fill.fee.ToString());
            mFillCursor = std::max(mFillCursor, fill.time);
            continue;
        }
        // Classify calls mVenue->GetOrder(symbol, order_id) (weight 4 on
        // Binance.US) while holding RiskGatedVenue::mMutex; OwnedOrders caches
        // both owned and foreign verdicts, bounding that lookup to at most once
        // per unknown order (shared with Runner's OrderTracker).
        const auto verdict = mOrders->Classify(fill, *mVenue);
        const bool lead_over = now >= mCountStart + mCountLead;
        if (verdict.ownership == FillOwnership::kUnverified) {
            if (fill.time < mCountStart && lead_over) {
                // Stamped before the start and still not verified once the
                // lead has passed: not held back for as long as the venue
                // cannot answer.
                DropPreStartFill(fill);
                continue;
            }
            spdlog::warn(
                "risk: could not verify ownership of fill {} (order {}): {}; "
                "retrying on next poll",
                fill.fill_id, fill.order_id, verdict.detail);
            earliest_unverified =
                earliest_unverified ? std::min(*earliest_unverified, fill.time)
                                    : fill.time;
            continue;
        }
        if (verdict.ownership == FillOwnership::kForeign) {
            if (!fill.fill_id.empty()) {
                mSeenFills.emplace(fill.fill_id, fill.time);
            }
            if (mOrders->NoteForeignFillWarned(fill.fill_id)) {
                spdlog::warn(
                    "risk: ignoring foreign fill {} on {} for order {} ({})",
                    fill.fill_id, fill.symbol, fill.order_id, verdict.detail);
            }
            mFillCursor = std::max(mFillCursor, fill.time);
            continue;
        }
        if (fill.time < mCountStart &&
            !mOrders->PlacedOrder(fill.order_id, fill.symbol)) {
            if (!lead_over &&
                !mOrders->KnowsOrder(fill.order_id, fill.symbol)) {
                // Its order may be the run's and not known yet (an unanswered
                // placement not claimed yet): read it again next time, until
                // the lead has passed after the start too. One known but
                // adopted never becomes the run's: dropped at once below.
                earliest_unverified =
                    earliest_unverified
                        ? std::min(*earliest_unverified, fill.time)
                        : fill.time;
                continue;
            }
            DropPreStartFill(fill);
            continue;
        }
        if (!mSeenFills.emplace(fill.fill_id, fill.time).second) {
            continue;
        }
        CountFill(fill);
        if (!mHeldEntries.empty() && !fill.order_id.empty() &&
            fill.quantity.Sign() > 0) {
            const types::Symbol norm =
                types::NormalizeSymbol(fill.symbol).value_or(fill.symbol);
            if (auto held_it = mHeldEntries.find(norm);
                held_it != mHeldEntries.end()) {
                if (auto claimed =
                        mOrders->FindClaimedByOrder(fill.order_id, norm)) {
                    const std::string fq_key = norm + '\n' + fill.order_id;
                    Decimal& seen_qty = mHeldFillQuantities[fq_key];
                    seen_qty += fill.quantity;
                    if (claimed->request.quantity.Sign() <= 0 ||
                        seen_qty >= claimed->request.quantity) {
                        mHeldFillQuantities.erase(fq_key);
                        held_it->second.erase(claimed->placement_id);
                        if (held_it->second.empty()) {
                            mHeldEntries.erase(held_it);
                        }
                    }
                }
            }
        }
        mFillCursor = std::max(mFillCursor, fill.time);
    }
    mFillCursor = std::max(mFillCursor, now - kFillLookback);
    if (earliest_unverified) {
        mFillCursor = std::min(mFillCursor, *earliest_unverified);
    }
    std::erase_if(mSeenFills, [this](const auto& seen) {
        return seen.second < mFillCursor;
    });
    if (DayOf(now) > mDay) {
        NewDay(DayOf(now));
    }
    return {};
}

void RiskGatedVenue::CountFill(const types::Fill& fill) {
    // A fill from a new day starts that day's count before it is applied.
    // The day never goes back: a fill of yesterday reported after
    // midnight, or one stamped before the start (clock skew), counts
    // towards the current day rather than restarting it.
    if (const auto day = std::max(DayOf(fill.time), mDay); day != mDay) {
        NewDay(day);
    }
    const Decimal before = mPnl.Realized(fill.symbol);
    const Decimal held = mPnl.Held(fill.symbol);
    mPnl.Apply(fill);
    const types::Symbol fill_norm =
        types::NormalizeSymbol(fill.symbol).value_or(fill.symbol);
    NoteFillOfCloseLocked(fill, fill_norm);
    const Decimal gained = mPnl.Realized(fill.symbol) - before;
    mTotalRealized += gained;
    // With shorts, the fills that close a position: a sell of a long, a
    // buy of a short (a short sale realizes only its fee).
    const bool closing = fill.side == Side::kSell
                             ? !mLimits.shorts || held.Sign() > 0
                             : mLimits.shorts && held.IsNegative();
    if (closing) {
        mConsecutiveLosses = gained.Sign() < 0 ? mConsecutiveLosses + 1 : 0;
        if (auto* slot = FindSlot(fill_norm)) {
            slot->consecutive_losses =
                gained.Sign() < 0 ? slot->consecutive_losses + 1 : 0;
        }
    }
}

void RiskGatedVenue::DropPreStartFill(const types::Fill& fill) {
    // In the lead before the start, of an order this run did not place (an
    // earlier run's or a manual one, which a venue that does not share its
    // fills still reports as ours; one the strategy adopted, whose fill is in
    // the starting balances), or one whose ownership could not be checked.
    if (!fill.fill_id.empty()) {
        mSeenFills.emplace(fill.fill_id, fill.time);
    }
    if (mOrders->NoteForeignFillWarned(fill.fill_id)) {
        spdlog::info(
            "risk: not counting fill {} on {} stamped before the start, of "
            "order {} this run did not place or could not check",
            fill.fill_id, fill.symbol, fill.order_id);
    }
    mFillCursor = std::max(mFillCursor, fill.time);
}

std::optional<Decimal> RiskGatedVenue::Drawdown(types::Timestamp now) {
    const auto unrealized = Unrealized(now);
    if (!unrealized) {
        return std::nullopt;
    }
    const Decimal equity = mTotalRealized + *unrealized;
    mPeakEquity = std::max(mPeakEquity, equity);
    return mPeakEquity - equity;
}

bool RiskGatedVenue::IsDustLocked(
    const types::Symbol& symbol, const Decimal& quantity,
    std::optional<Decimal> price) const {
    if (quantity.Sign() <= 0) {
        return false;
    }
    std::function<types::Result<types::SymbolInfo>(const types::Symbol&)> info;
    {
        std::lock_guard lock(mPriceMutex);
        info = mSymbolInfo;
    }
    if (!info) {
        return false;
    }
    const auto rules = info(symbol);
    return rules && rules->IsDust(quantity, price);
}

bool RiskGatedVenue::IsCloseableQuantityLocked(const types::Symbol& norm,
                                               const Decimal& quantity,
                                               bool check_dust,
                                               types::Timestamp now) const {
    if (quantity.Sign() <= 0) {
        return false;
    }
    std::function<types::Result<types::SymbolInfo>(const types::Symbol&)> info;
    {
        std::lock_guard lock(mPriceMutex);
        info = mSymbolInfo;
    }
    const auto price = ReferencePriceFor(norm, now);
    std::optional<types::SymbolInfo> rules;
    if (info) {
        if (auto fetched = info(norm)) {
            rules = std::move(*fetched);
        }
    }
    if (check_dust && rules && rules->IsDust(quantity, price)) {
        return false;
    }
    Decimal rounded = quantity;
    if (rules && rules->lot_size.Sign() > 0) {
        rounded =
            rounded.RoundToIncrement(rules->lot_size, types::Rounding::kDown);
    }
    if (rounded.Sign() <= 0) {
        return false;
    }
    if (check_dust && rules && rules->IsDust(rounded, price)) {
        return false;
    }
    return true;
}

Decimal RiskGatedVenue::KnownCloseFill::Unseen() const {
    // Order by order: one close's fills seen ahead of its status must not
    // count against what another has filled.
    Decimal unseen;
    for (const auto& [id, order] : orders) {
        (void)id;
        unseen +=
            std::max(Decimal(), order.filled_on_venue - order.seen_in_pnl);
    }
    Decimal maybe_seen;
    for (const auto& [id, quantity] : candidates) {
        (void)id;
        maybe_seen += quantity;
    }
    return unseen + std::max(Decimal(), unanswered_filled - maybe_seen);
}

void RiskGatedVenue::StartCloseFillLocked(
    const types::Symbol& norm, const std::string& order_id,
    std::uint64_t placement_id, Side side,
    const Decimal& filled_on_venue) const {
    auto it = mCloseFills.find(norm);
    if (it != mCloseFills.end() && it->second.side != side) {
        mCloseFills.erase(it);  // the other way round: another position
        it = mCloseFills.end();
    }
    if (it == mCloseFills.end()) {
        it = mCloseFills.emplace(norm, KnownCloseFill{}).first;
        it->second.side = side;
    }
    KnownCloseFill& known = it->second;
    // An earlier close whose order never became known has no id to match its
    // fills by: what it sold, as far as known, stays allowed for.
    if (known.order_id.empty() && known.placement_id != 0) {
        Decimal maybe_seen;
        for (const auto& [id, quantity] : known.candidates) {
            (void)id;
            maybe_seen += quantity;
        }
        if (known.unanswered_filled > maybe_seen) {
            known.orders["unanswered-" + std::to_string(known.placement_id)]
                .filled_on_venue = known.unanswered_filled - maybe_seen;
        }
    }
    known.candidates.clear();
    known.unanswered_filled = Decimal();
    known.order_id = order_id;
    known.placement_id = placement_id;
    if (order_id.empty()) {
        known.unanswered_filled = filled_on_venue;
    } else {
        Decimal& filled = known.orders[order_id].filled_on_venue;
        filled = std::max(filled, filled_on_venue);
    }
}

void RiskGatedVenue::BindPendingCloseOrderLocked(const types::Symbol& norm,
                                                 const std::string& order_id,
                                                 Side side) const {
    if (order_id.empty()) {
        return;
    }
    auto it = mCloseFills.find(norm);
    if (it == mCloseFills.end() || !it->second.order_id.empty() ||
        it->second.side != side) {
        return;
    }
    KnownCloseFill& known = it->second;
    KnownCloseFill::Order& order = known.orders[order_id];
    order.filled_on_venue =
        std::max(order.filled_on_venue, known.unanswered_filled);
    if (const auto seen = known.candidates.find(order_id);
        seen != known.candidates.end()) {
        order.seen_in_pnl += seen->second;
    }
    known.order_id = order_id;
    known.unanswered_filled = Decimal();
    known.candidates.clear();
}

void RiskGatedVenue::NoteCloseFilledLocked(
    const types::Symbol& norm, const std::string& order_id, Side side,
    const Decimal& filled_on_venue) const {
    if (filled_on_venue.Sign() <= 0) {
        return;
    }
    BindPendingCloseOrderLocked(norm, order_id, side);
    auto it = mCloseFills.find(norm);
    if (it == mCloseFills.end() || it->second.side != side) {
        // Without an order id there is nothing to start an entry from.
        if (!order_id.empty()) {
            StartCloseFillLocked(norm, order_id, 0, side, filled_on_venue);
        }
        return;
    }
    KnownCloseFill& known = it->second;
    if (order_id.empty()) {
        if (known.order_id.empty()) {
            known.unanswered_filled =
                std::max(known.unanswered_filled, filled_on_venue);
        }
        return;
    }
    Decimal& filled = known.orders[order_id].filled_on_venue;
    filled = std::max(filled, filled_on_venue);
}

void RiskGatedVenue::NoteFillOfCloseLocked(const types::Fill& fill,
                                           const types::Symbol& norm) {
    const auto cf = mCloseFills.find(norm);
    if (cf == mCloseFills.end()) {
        return;
    }
    KnownCloseFill& known = cf->second;
    // An unanswered close whose placement this fill's order was claimed for:
    // its order is known now.
    if (known.order_id.empty() && known.placement_id != 0 &&
        !fill.order_id.empty()) {
        if (auto claimed = mOrders->FindClaimedByOrder(fill.order_id, norm);
            claimed && claimed->placement_id == known.placement_id) {
            BindPendingCloseOrderLocked(norm, fill.order_id, known.side);
        }
    }
    if (fill.side == known.side && !fill.order_id.empty()) {
        if (const auto order = known.orders.find(fill.order_id);
            order != known.orders.end()) {
            order->second.seen_in_pnl += fill.quantity;
        } else if (known.order_id.empty()) {
            known.candidates[fill.order_id] += fill.quantity;
        }
    }
    DropSettledCloseFillLocked(norm);
}

void RiskGatedVenue::DropSettledCloseFillLocked(
    const types::Symbol& norm) const {
    const auto cf = mCloseFills.find(norm);
    if (cf == mCloseFills.end() || mClosing.contains(norm)) {
        return;  // a close still working may yet fill more
    }
    const KnownCloseFill& known = cf->second;
    // All that the closes filled has been seen; or the fills alone show the
    // position gone (sold by other orders, say, where a close was taken to
    // have filled because the holding had vanished), so nothing counted as
    // held is left for the allowance to come off. Otherwise it stays, across
    // a position built again too: if the venue's fills never show what a
    // close sold, it is all that keeps that from being counted as held.
    const Decimal held = mPnl.Held(norm);
    const bool gone =
        known.side == Side::kSell ? held.Sign() <= 0 : held.Sign() >= 0;
    if (known.Unseen().Sign() <= 0 || gone) {
        mCloseFills.erase(cf);
    }
}

Decimal RiskGatedVenue::EffectivePnlHeldLocked(
    const types::Symbol& norm) const {
    Decimal qty = mPnl.Held(norm);
    if (const auto it = mCloseFills.find(norm); it != mCloseFills.end()) {
        const Decimal unseen = it->second.Unseen();
        if (unseen.Sign() > 0) {
            if (it->second.side == Side::kSell && qty.Sign() > 0) {
                qty = std::max(Decimal(), qty - unseen);
            } else if (it->second.side == Side::kBuy && qty.Sign() < 0) {
                qty = std::min(Decimal(), qty + unseen);
            }
        }
    }
    return qty;
}

bool RiskGatedVenue::HasCloseableVenueHoldingLocked(
    const types::Symbol& norm, Side close_side, bool venue_reported_at_close,
    types::Timestamp now) const {
    auto positions = mVenue->GetPositions();
    if (!positions) {
        return true;  // fail safe while venue holdings cannot be read
    }
    std::optional<Decimal> pos_qty;
    for (const auto& pos : *positions) {
        const types::Symbol sym =
            types::NormalizeSymbol(pos.symbol).value_or(pos.symbol);
        if (sym == norm) {
            pos_qty = pos.quantity;
            break;
        }
    }
    if (close_side == Side::kBuy) {
        if (pos_qty && pos_qty->Sign() < 0) {
            return IsCloseableQuantityLocked(norm, -*pos_qty, false, now);
        }
        if (venue_reported_at_close) {
            return false;
        }
        const Decimal pnl_short = -EffectivePnlHeldLocked(norm);
        return pnl_short.Sign() > 0 &&
               IsCloseableQuantityLocked(norm, pnl_short, false, now);
    }
    if (pos_qty) {
        return pos_qty->Sign() > 0 &&
               IsCloseableQuantityLocked(norm, *pos_qty, true, now);
    }
    const auto parts = types::SplitSymbol(norm);
    if (parts && parts->quote.has_value()) {
        auto balances = mVenue->GetBalances();
        if (!balances) {
            return true;
        }
        for (const auto& bal : *balances) {
            if (bal.asset == parts->base) {
                return bal.total.Sign() > 0 &&
                       IsCloseableQuantityLocked(norm, bal.total, true, now);
            }
        }
        if (venue_reported_at_close) {
            return false;
        }
    } else if (venue_reported_at_close) {
        return false;
    }
    const Decimal pnl_long = EffectivePnlHeldLocked(norm);
    return pnl_long.Sign() > 0 &&
           IsCloseableQuantityLocked(norm, pnl_long, true, now);
}

void RiskGatedVenue::EraseClosingLocked(const types::Symbol& norm) const {
    mClosing.erase(norm);
    DropSettledCloseFillLocked(norm);
}

bool RiskGatedVenue::IsClosingLocked(const types::Symbol& norm,
                                     types::Timestamp now,
                                     ClosingLook look) const {
    auto it = mClosing.find(norm);
    if (it == mClosing.end()) {
        return false;
    }
    // Past kCloseInterval the close is given up on, whatever the venue says,
    // so that a strategy's exits are never held up for longer. The venue is
    // still asked this once: nobody may have looked since the order was
    // placed, and what it sold must not be taken for held when the symbol is
    // closed again.
    const bool expired = now - it->second.started_at >= kCloseInterval;
    // Each look at the venue costs up to three calls, and every order the
    // gate checks comes through here (a market maker's quotes, say), so for
    // an order the venue is asked at most once per kClosingCheckInterval (or
    // per watch_interval, if that is shorter) and the last answer, closing,
    // stands in between. A strategy that asks acts on the answer and may not
    // ask again before its next bar, so its question goes to the venue;
    // except while the order's acknowledgement is that recent, which is the
    // venue's word already (and a venue may not find an order it has only
    // just taken). Before the symbol is closed again the venue is asked
    // whatever the age: what the order has sold must be known.
    const auto age = now - it->second.checked_at;
    const bool recent =
        age >= std::chrono::milliseconds::zero() &&
        age < std::min(mLimits.watch_interval, kClosingCheckInterval);
    const bool stands = look == ClosingLook::kForOrder
                            ? recent
                            : look == ClosingLook::kForStrategy &&
                                  it->second.acknowledged && recent;
    if (!expired && stands) {
        return true;
    }
    it->second.acknowledged = false;
    it->second.checked_at = now;
    bool status_checked = false;
    if (it->second.order_id.empty() && it->second.pending) {
        if (it->second.pending->id != 0) {
            const auto claimed =
                mOrders->FindClaimedByPlacement(it->second.pending->id);
            if (!claimed.empty() && !claimed[0].order_id.empty()) {
                it->second.order_id = claimed[0].order_id;
                it->second.pending.reset();
                BindPendingCloseOrderLocked(norm, it->second.order_id,
                                            it->second.side);
            }
        }
        if (it->second.order_id.empty() && it->second.pending) {
            auto looked = mVenue->LookupPendingPlacement(*it->second.pending);
            if (looked && !looked->found.empty() &&
                !looked->found[0].order_id.empty()) {
                const auto& st = looked->found[0];
                if (it->second.pending->id != 0) {
                    mOrders->ClaimPending(it->second.pending->id, 0,
                                          st.order_id, norm);
                }
                it->second.order_id = st.order_id;
                it->second.pending.reset();
                BindPendingCloseOrderLocked(norm, st.order_id, it->second.side);
                status_checked = true;
                if (st.state == types::OrderState::kFilled ||
                    st.filled_quantity.Sign() > 0) {
                    const Decimal filled =
                        (st.state == types::OrderState::kFilled &&
                         st.filled_quantity.IsZero())
                            ? it->second.quantity
                            : st.filled_quantity;
                    NoteCloseFilledLocked(norm, st.order_id, it->second.side,
                                          filled);
                }
                if (!types::IsActive(st.state)) {
                    EraseClosingLocked(norm);
                    return false;
                }
            }
        }
    }
    if (!status_checked && !it->second.order_id.empty()) {
        auto status = mVenue->GetOrder(norm, it->second.order_id);
        if (status) {
            if (status->state == types::OrderState::kFilled ||
                status->filled_quantity.Sign() > 0) {
                const Decimal filled =
                    (status->state == types::OrderState::kFilled &&
                     status->filled_quantity.IsZero())
                        ? it->second.quantity
                        : status->filled_quantity;
                NoteCloseFilledLocked(norm, it->second.order_id,
                                      it->second.side, filled);
            }
            if (!types::IsActive(status->state)) {
                EraseClosingLocked(norm);
                return false;
            }
        } else if (status.error().category == ErrorCategory::kNotFound) {
            bool active_in_open = false;
            if (auto open = mVenue->GetOpenOrders()) {
                active_in_open = std::ranges::any_of(
                    *open, [&](const types::OrderStatus& ord) {
                        const types::Symbol ord_norm =
                            types::NormalizeSymbol(ord.symbol)
                                .value_or(ord.symbol);
                        return ord.order_id == it->second.order_id &&
                               ord_norm == norm && types::IsActive(ord.state);
                    });
            }
            if (!active_in_open) {
                if (it->second.venue_reported_holding &&
                    !HasCloseableVenueHoldingLocked(
                        norm, it->second.side,
                        it->second.venue_reported_holding, now)) {
                    NoteCloseFilledLocked(norm, it->second.order_id,
                                          it->second.side, it->second.quantity);
                }
                EraseClosingLocked(norm);
                return false;
            }
        }
    }
    if (!HasCloseableVenueHoldingLocked(
            norm, it->second.side, it->second.venue_reported_holding, now)) {
        if (it->second.venue_reported_holding) {
            NoteCloseFilledLocked(norm, it->second.order_id, it->second.side,
                                  it->second.quantity);
        }
        EraseClosingLocked(norm);
        return false;
    }
    if (expired) {
        EraseClosingLocked(norm);
        return false;
    }
    return true;
}

bool RiskGatedVenue::ClosingPosition(const types::Symbol& symbol) const {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    std::lock_guard lock(mMutex);
    return IsClosingLocked(norm, mClock(), ClosingLook::kForStrategy);
}

std::map<types::Symbol, Decimal> RiskGatedVenue::Holdings(
    const std::vector<types::Position>& positions, bool fills,
    types::Timestamp now) const {
    std::map<types::Symbol, Decimal> held;
    for (const auto& position : positions) {
        const types::Symbol norm =
            types::NormalizeSymbol(position.symbol).value_or(position.symbol);
        held[norm] = position.quantity;
    }
    if (fills) {
        for (const auto& position : mPnl.Positions()) {
            const types::Symbol norm = types::NormalizeSymbol(position.symbol)
                                           .value_or(position.symbol);
            const Decimal eff = EffectivePnlHeldLocked(norm);
            Decimal& h = held[norm];
            // With shorts, the larger position either way (the venue's on a
            // tie).
            if (!mLimits.shorts) {
                h = std::max(h, eff);
            } else if (eff.Abs() > h.Abs()) {
                h = eff;
            }
        }
    }
    std::erase_if(held, [this, now](const auto& h) {
        return h.second.Sign() == 0 ||
               (h.second.Sign() > 0 &&
                IsDustLocked(h.first, h.second,
                             ReferencePriceFor(h.first, now)));
    });
    return held;
}

void RiskGatedVenue::Close(const types::Symbol& symbol, const Decimal& held,
                           bool venue_has_position, const std::string& reason,
                           types::Timestamp now) {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    mLastClose[norm] = now;
    if (auto open = mVenue->GetOpenOrders()) {
        for (const auto& order : *open) {
            const types::Symbol ord_norm =
                types::NormalizeSymbol(order.symbol).value_or(order.symbol);
            if (ord_norm != norm) {
                continue;
            }
            if (auto cancelled = mVenue->CancelOrder(order.order_id);
                !cancelled) {
                spdlog::warn("risk: could not cancel {} before closing {}: {}",
                             order.order_id, symbol,
                             cancelled.error().ToString());
            }
        }
    } else {
        spdlog::warn(
            "risk: could not read the open orders before closing {}: {}",
            symbol, open.error().ToString());
    }

    bool venue_reported = venue_has_position;
    Decimal quantity = held.Abs();
    if (held.Sign() > 0) {
        // No more than the account has: the loss count knows this run's
        // fills, not coins sold or withdrawn outside it.
        auto parts = types::SplitSymbol(norm);
        auto balances = mVenue->GetBalances();
        if (parts && balances) {
            for (const auto& balance : *balances) {
                if (balance.asset == parts->base && balance.total.Sign() > 0) {
                    venue_reported = true;
                    quantity = std::min(quantity, balance.total);
                }
            }
        }
    }
    std::function<types::Result<types::SymbolInfo>(const types::Symbol&)> info;
    {
        std::lock_guard lock(mPriceMutex);
        info = mSymbolInfo;
    }
    const auto price = ReferencePriceFor(norm, now);
    std::optional<types::SymbolInfo> rules;
    if (info) {
        if (auto fetched = info(norm)) {
            rules = std::move(*fetched);
        }
    }
    if (held.Sign() > 0 && rules && rules->IsDust(quantity, price)) {
        mClosing.erase(norm);
        return;
    }
    if (rules && rules->lot_size.Sign() > 0) {
        // Fees taken in the coin can leave less than a lot over.
        quantity = quantity.RoundToIncrement(rules->lot_size,
                                             types::Rounding::kDown);
    }
    if (held.Sign() > 0 && rules &&
        (quantity.Sign() <= 0 || rules->IsDust(quantity, price))) {
        mClosing.erase(norm);
        return;
    }
    if (quantity.Sign() <= 0) {
        mClosing.erase(norm);
        spdlog::warn("risk: cannot close {} {}: less than one lot",
                     held.ToString(), symbol);
        return;
    }
    types::OrderRequest close;
    close.symbol = symbol;
    close.side = held.Sign() > 0 ? Side::kSell : Side::kBuy;
    close.type = types::OrderType::kMarket;
    close.quantity = quantity;
    auto placed = mVenue->PlaceOrder(close);
    if (!placed) {
        if (IsAckMismatch(placed.error())) {
            mClosing.erase(norm);
            HaltSymbolLocked(norm, placed.error().message);
        } else if (placed.error().MayHaveTakenEffect()) {
            std::optional<PendingPlacement> pending =
                mVenue->ReportsPendingPlacements()
                    ? mVenue->LastPendingPlacement()
                    : std::optional<PendingPlacement>(
                          BuildPendingPlacement(close, now));
            if (pending) {
                const std::uint64_t pid = mOrders->RememberPending(*pending);
                StartCloseFillLocked(norm, {}, pid, close.side, Decimal());
                mClosing[norm] =
                    ActiveClose{{},  std::move(pending), close.side, quantity,
                                now, venue_reported};
            } else {
                mClosing.erase(norm);
            }
        } else {
            mClosing.erase(norm);
        }
        spdlog::error("risk: could not close {} {} ({}): {}",
                      quantity.ToString(), symbol, reason,
                      placed.error().ToString());
        return;
    }
    if (auto bad = CheckAcknowledgement(*placed)) {
        mClosing.erase(norm);
        spdlog::error("risk: {} close acknowledgement mismatch on {}: {}",
                      mVenue->Name(), symbol, *bad);
        if (!placed->order_id.empty() && types::IsActive(placed->state)) {
            if (auto cancelled = mVenue->CancelOrder(placed->order_id);
                !cancelled) {
                spdlog::warn("risk: could not cancel mismatched order {}: {}",
                             placed->order_id, cancelled.error().ToString());
            }
        }
        HaltSymbolLocked(norm, *bad);
        return;
    }
    mOrders->RememberOrder(placed->order_id, norm);
    if (types::IsActive(placed->state)) {
        StartCloseFillLocked(norm, placed->order_id, 0, close.side, Decimal());
        // The acknowledgement is the venue's latest word on the order.
        mClosing[norm] = ActiveClose{
            placed->order_id, std::nullopt, close.side, quantity, now,
            venue_reported,   now,          true};
    } else {
        mClosing.erase(norm);
        if (placed->state == types::OrderState::kFilled) {
            StartCloseFillLocked(norm, placed->order_id, 0, close.side,
                                 quantity);
        } else {
            // It sold nothing; an earlier close's unseen fills still count.
            DropSettledCloseFillLocked(norm);
        }
    }
    CloseOrderCallback on_close;
    {
        std::lock_guard lock(mPriceMutex);
        on_close = mOnCloseOrder;
    }
    if (on_close && !placed->order_id.empty()) {
        types::RecordedOrder recorded;
        recorded.venue = std::string(mVenue->Name());
        recorded.order_id = placed->order_id;
        recorded.client_order_id = placed->client_order_id;
        recorded.symbol = types::NormalizeSymbol(symbol).value_or(symbol);
        recorded.side = close.side;
        recorded.type = close.type;
        recorded.placed_at =
            placed->time != types::Timestamp{} ? placed->time : now;
        on_close(recorded);
    }
    util::Notice("risk: closing " + quantity.ToString() + " " + symbol +
                 " at market (" + reason + "): order " + placed->order_id);
}

types::Result<void> RiskGatedVenue::Watch(types::Timestamp now) {
    if (auto caught = CatchUpFills(now); !caught) {
        // The close that waited for the open goes without the latest fills:
        // the orders that protected the positions are cancelled already.
        if (const auto everything = TakePendingClose(now)) {
            CloseHeld({}, everything, now);
        }
        return caught;
    }
    std::optional<Decimal> drawdown;
    if (mLimits.max_drawdown || mLimits.max_drawdown_close) {
        drawdown = Drawdown(now);
        // max_drawdown fails closed at the next order; the close cannot.
        if (mLimits.max_drawdown_close && !drawdown && !mDrawdownUnknown) {
            spdlog::warn(
                "risk: drawdown unknown (a held symbol has no current "
                "price), so max_drawdown_close cannot act");
        }
        mDrawdownUnknown = !drawdown.has_value();
    }

    // The symbols max_loss_per_position closes now, and why.
    std::map<types::Symbol, std::string> closing;
    if (mLimits.max_drawdown_close && drawdown &&
        *drawdown < *mLimits.max_drawdown_close && !mPendingDrawdownClose) {
        // A later fall cancels afresh. Not while a close waits for the open:
        // a fall that eases and returns overnight has cancelled already.
        mDrawdownClosed = false;
    }
    if (mLimits.max_drawdown_close && drawdown &&
        *drawdown >= *mLimits.max_drawdown_close) {
        // Halts and cancels at each breach; closes what is still held at most
        // once a minute, however often the fall crosses the limit (a close
        // still on its way shows as held). The close waits here while the
        // market is shut.
        const std::string reason = "drawdown close limit reached (down " +
                                   drawdown->ToString() +
                                   " from the peak, limit " +
                                   mLimits.max_drawdown_close->ToString() + ")";
        if (!mLastDrawdownClose ||
            now - *mLastDrawdownClose >= kCloseInterval) {
            mPendingDrawdownClose = reason;
        }
        mHalted = true;  // again after a Resume, while the fall stands
        // A new breach (not the same fall seen again) logs and cancels. Only
        // the first since Resume or the day's start is posted: a fall that
        // keeps crossing the limit would post at every crossing.
        const bool new_breach = !mDrawdownClosed;
        const std::string message =
            "risk: trading halted: " + reason + "; closing every position";
        if (!mDrawdownNoticed.exchange(true)) {
            util::Notice(message);
        } else if (new_breach) {
            spdlog::warn("{}", message);
        }
        if (new_breach) {
            mDrawdownClosed = true;
            if (auto cancelled = mVenue->CancelAll(); !cancelled) {
                spdlog::warn("risk: could not cancel the open orders: {}",
                             cancelled.error().ToString());
            }
        }
    } else if (mHasPositionLossLimit) {
        for (const auto& position : mPnl.Positions()) {
            if (position.quantity.Sign() == 0) {
                continue;
            }
            const types::Symbol pos_norm =
                types::NormalizeSymbol(position.symbol)
                    .value_or(position.symbol);
            const auto max_loss = MaxLossPerPositionFor(pos_norm);
            if (!max_loss) {
                continue;
            }
            const auto price = ReferencePriceFor(pos_norm, now);
            if (!price) {
                continue;  // not known: the strategy's own stop stands
            }
            if (position.quantity.Sign() > 0 &&
                IsDustLocked(pos_norm, position.quantity, price)) {
                continue;
            }
            const Decimal loss =
                position.quantity * (position.average_price - *price);
            if (loss < *max_loss) {
                continue;
            }
            const auto last = mLastClose.find(pos_norm);
            if (last != mLastClose.end() &&
                now - last->second < kCloseInterval) {
                continue;  // closing already
            }
            const std::string reason =
                "position loss limit reached (down " + loss.ToString() +
                ", limit " + max_loss->ToString() + ")";
            const auto day = DayOf(now);
            const auto stopped = mStopped.find(pos_norm);
            const bool paused =
                stopped != mStopped.end() && stopped->second == day;
            mStopped[pos_norm] = day;
            if (HasOpenMarketPrice(pos_norm, now)) {
                closing[pos_norm] = reason;
            } else if (!paused) {
                // A quote from a shut market can be far from where it opens:
                // it pauses the symbol, and only a loss that stands at a
                // price from the open session sells.
                util::Notice("risk: no new positions in " + pos_norm +
                             " today: " + reason +
                             "; that is not at a price from the open market, "
                             "so the position is closed only if the loss "
                             "stands at one");
            }
        }
    }
    const auto everything = TakePendingClose(now);
    if (!closing.empty() || everything) {
        CloseHeld(closing, everything, now);
    }
    return {};
}

std::optional<std::string> RiskGatedVenue::TakePendingClose(
    types::Timestamp now) {
    if (!mPendingDrawdownClose || !mHours.IsOpen(now)) {
        return std::nullopt;
    }
    mLastDrawdownClose = now;
    return std::exchange(mPendingDrawdownClose, std::nullopt);
}

void RiskGatedVenue::CloseHeld(
    const std::map<types::Symbol, std::string>& closing,
    const std::optional<std::string>& everything, types::Timestamp now) {
    // An earlier close still listed as working is looked at first, so that
    // what it has sold is not closed a second time.
    std::vector<types::Symbol> earlier;
    for (const auto& [symbol, close] : mClosing) {
        (void)close;
        if (everything || closing.contains(symbol)) {
            earlier.push_back(symbol);
        }
    }
    // One the venue shows still working is left to finish: it is selling
    // the whole holding already, and the symbol is looked at again within a
    // minute while the limit stands.
    std::set<types::Symbol> working;
    for (const types::Symbol& symbol : earlier) {
        if (IsClosingLocked(symbol, now, ClosingLook::kBeforeClosing)) {
            working.insert(symbol);
        }
    }
    // What to close is what is held, as the gate counts it: the venue's
    // position too, if it reports more.
    auto positions = mVenue->GetPositions();
    if (!positions) {
        spdlog::warn("risk: could not read positions; closing what filled: {}",
                     positions.error().ToString());
    }
    std::set<types::Symbol> in_positions;
    if (positions) {
        for (const auto& pos : *positions) {
            if (pos.quantity.Sign() != 0) {
                in_positions.insert(
                    types::NormalizeSymbol(pos.symbol).value_or(pos.symbol));
            }
        }
    }
    const auto held = Holdings(
        positions ? *positions : std::vector<types::Position>{}, true, now);
    for (const auto& [symbol, quantity] : held) {
        if (!mLimits.shorts && quantity.Sign() < 0) {
            continue;
        }
        if (working.contains(symbol)) {
            continue;
        }
        const bool has_pos = in_positions.contains(symbol);
        if (everything) {
            Close(symbol, quantity, has_pos, *everything, now);
        } else if (const auto why = closing.find(symbol);
                   why != closing.end()) {
            Close(symbol, quantity, has_pos, why->second, now);
        }
    }
}

std::optional<RiskGatedVenue::LossBlock> RiskGatedVenue::Losses(
    types::Timestamp now) {
    if (mLimits.max_daily_loss) {
        const Decimal loss = -mPnl.Realized();
        if (loss >= *mLimits.max_daily_loss) {
            return LossBlock{"daily loss limit reached (lost " +
                             loss.ToString() + ", limit " +
                             mLimits.max_daily_loss->ToString() + ")"};
        }
    }
    if (mLimits.max_consecutive_losses &&
        mConsecutiveLosses >= *mLimits.max_consecutive_losses) {
        return LossBlock{std::to_string(mConsecutiveLosses) +
                         " consecutive losing sells (limit " +
                         std::to_string(*mLimits.max_consecutive_losses) + ")"};
    }
    if (mLimits.max_drawdown) {
        // Fails closed: with something held that cannot be priced, the
        // drawdown is unknown.
        const auto drawdown = Drawdown(now);
        if (!drawdown) {
            return LossBlock{
                "drawdown unknown: a held symbol has no current price", false};
        }
        if (*drawdown >= *mLimits.max_drawdown) {
            return LossBlock{"drawdown limit reached (down " +
                             drawdown->ToString() + " from the peak, limit " +
                             mLimits.max_drawdown->ToString() + ")"};
        }
    }
    return std::nullopt;
}

types::Result<Decimal> RiskGatedVenue::Equity(const types::Symbol& symbol,
                                              types::Timestamp now) {
    auto parts = types::SplitSymbol(symbol);
    if (!parts) {
        return std::unexpected(parts.error());
    }
    const std::string quote =
        parts->quote.value_or(mLimits.default_quote_asset);
    auto balances = mVenue->GetBalances();
    if (!balances) {
        return std::unexpected(balances.error());
    }
    Decimal equity;
    for (const auto& balance : *balances) {
        if (balance.total.Sign() == 0) {
            continue;
        }
        if (balance.asset == quote) {
            equity += balance.total;
            continue;
        }
        // A coin's symbol names its quote; an equity's is the asset itself.
        auto price = ReferencePriceFor(balance.asset + "/" + quote, now);
        if (!price) {
            price = ReferencePriceFor(balance.asset, now);
        }
        if (!price) {
            if (mUnpricedAssets.insert(balance.asset).second) {
                spdlog::warn(
                    "risk: {} {} is left out of equity: no price for it",
                    balance.total.ToString(), balance.asset);
            }
            continue;
        }
        equity += balance.total * *price;
    }
    return equity;
}

std::optional<Decimal> RiskGatedVenue::ReferencePriceFor(
    const types::Symbol& symbol, types::Timestamp now) const {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    const auto max_age = MaxPriceAgeFor(norm);
    std::lock_guard lock(mPriceMutex);
    auto it = mPrices.find(norm);
    if (it == mPrices.end()) {
        return std::nullopt;
    }
    if (max_age && now - it->second.time > *max_age) {
        return std::nullopt;
    }
    return it->second.price;
}

std::optional<Decimal> RiskGatedVenue::FeePriceFor(const types::Symbol& symbol,
                                                   types::Timestamp now) const {
    if (const auto price = ReferencePriceFor(symbol, now)) {
        return price;
    }
    std::function<std::optional<Decimal>(const types::Symbol&)> lookup;
    {
        std::lock_guard lock(mPriceMutex);
        lookup = mFeePriceLookup;
    }
    // Called from CatchUpFills -> mPnl.Apply while mMutex is held; in Runner,
    // FeePriceCache caches positive and negative bar lookups so HTTP calls
    // happen only on cache misses.
    return lookup ? lookup(symbol) : std::nullopt;
}

bool RiskGatedVenue::HasOpenMarketPrice(const types::Symbol& symbol,
                                        types::Timestamp now) const {
    // The session open now, or else the next one, which no price is from
    // yet (none on a market that never closes). The last session's closing
    // price is no nearer this open than a quote between them.
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    const auto session = mHours.CurrentOrNext(now);
    std::lock_guard lock(mPriceMutex);
    const auto it = mPrices.find(norm);
    return it != mPrices.end() &&
           (!session || it->second.time >= session->start);
}

std::optional<Decimal> RiskGatedVenue::PriceFor(
    const types::OrderRequest& request, types::Timestamp now) const {
    switch (request.type) {
        case types::OrderType::kLimit:
            return request.limit_price;
        case types::OrderType::kStop:
            return request.stop_price;
        case types::OrderType::kMarket:
            return ReferencePriceFor(request.symbol, now);
    }
    return ReferencePriceFor(request.symbol, now);
}

types::Result<void> RiskGatedVenue::CheckSize(
    const types::OrderRequest& request, const Decimal& price,
    const Decimal& held, const std::map<types::Symbol, Decimal>& holdings,
    const std::vector<types::OrderStatus>& open, types::Timestamp now) {
    const Decimal position = SideExposure(request.symbol, held, open,
                                          request.side, request.quantity) *
                             price;
    const auto max_position_notional = MaxPositionNotionalFor(request.symbol);
    if (max_position_notional && position > *max_position_notional) {
        return Reject("position notional " + position.ToString() +
                      " would exceed limit " +
                      max_position_notional->ToString());
    }

    if (mLimits.max_total_notional) {
        // Each symbol on its larger side; the order's own symbol at its price.
        std::set<types::Symbol> symbols{request.symbol};
        for (const auto& [symbol, quantity] : holdings) {
            symbols.insert(symbol);
        }
        for (const auto& order : open) {
            if (!order.symbol.empty()) {
                symbols.insert(
                    types::NormalizeSymbol(order.symbol).value_or(
                        order.symbol));
            }
        }
        Decimal total;
        for (const auto& symbol : symbols) {
            const auto found = holdings.find(symbol);
            const Decimal h =
                found != holdings.end() ? found->second : Decimal();
            const bool ordered = symbol == request.symbol;
            const auto extra = [&](Side side) {
                return ordered && request.side == side ? request.quantity
                                                       : Decimal();
            };
            Decimal quantity = std::max(
                SideExposure(symbol, h, open, Side::kBuy, extra(Side::kBuy)),
                Decimal());
            if (mLimits.shorts) {
                quantity = std::max(quantity,
                                    SideExposure(symbol, h, open, Side::kSell,
                                                 extra(Side::kSell)));
            }
            if (quantity.Sign() == 0) {
                continue;
            }
            const auto at = ordered ? std::optional<Decimal>(price)
                                    : ReferencePriceFor(symbol, now);
            if (!at) {
                return Reject("no current price for " + symbol +
                              " to count towards the total");
            }
            total += quantity * *at;
        }
        if (total > *mLimits.max_total_notional) {
            return Reject("total notional " + total.ToString() +
                          " would exceed limit " +
                          mLimits.max_total_notional->ToString());
        }
    }

    if (mLimits.max_symbol_share) {
        auto equity = Equity(request.symbol, now);
        if (!equity) {
            return Reject("could not work out equity: " +
                          equity.error().ToString());
        }
        if (equity->Sign() <= 0) {
            return Reject("equity " + equity->ToString() +
                          " is not above zero");
        }
        if (position > *mLimits.max_symbol_share * *equity) {
            return Reject("position notional " + position.ToString() +
                          " would be over " +
                          mLimits.max_symbol_share->ToString() + " of equity " +
                          equity->ToString());
        }
    }
    return {};
}

types::Result<types::OrderAcknowledgement> RiskGatedVenue::PlaceOrder(
    const types::OrderRequest& request) {
    ClearLastPendingPlacement(this);
    std::lock_guard lock(mMutex);
    types::OrderRequest normalized = request;
    normalized.symbol =
        types::NormalizeSymbol(request.symbol).value_or(request.symbol);
    if (auto admitted = Admit(normalized, 1); !admitted) {
        return std::unexpected(admitted.error());
    }
    if (!request.client_order_id.empty()) {
        mOrders->RememberClientId(request.client_order_id);
    }
    auto placed = mVenue->PlaceOrder(request);
    if (!placed) {
        if (IsAckMismatch(placed.error())) {
            HaltSymbolLocked(normalized.symbol, placed.error().message);
        } else if (placed.error().MayHaveTakenEffect()) {
            std::optional<PendingPlacement> pending =
                mVenue->ReportsPendingPlacements()
                    ? mVenue->LastPendingPlacement()
                    : std::optional<PendingPlacement>(
                          BuildPendingPlacement(normalized, mClock()));
            if (pending) {
                const std::uint64_t id = mOrders->RememberPending(*pending);
                HoldEntryLocked(normalized.symbol, id, placed.error().message);
                SetLastPendingPlacement(this, std::move(*pending));
            }
        }
        return placed;
    }
    if (auto bad = CheckAcknowledgement(*placed, request.client_order_id)) {
        spdlog::error("risk: {} order acknowledgement mismatch on {}: {}",
                      mVenue->Name(), normalized.symbol, *bad);
        if (!placed->order_id.empty() && types::IsActive(placed->state)) {
            if (auto cancelled = mVenue->CancelOrder(placed->order_id);
                !cancelled) {
                spdlog::warn("risk: could not cancel mismatched order {}: {}",
                             placed->order_id, cancelled.error().ToString());
            }
        }
        HaltSymbolLocked(normalized.symbol, *bad);
        return std::unexpected(AckMismatchError(mVenue->Name(), *bad));
    }
    mOrders->RememberOrder(placed->order_id, normalized.symbol);
    return placed;
}

types::Result<types::OcoAcknowledgement> RiskGatedVenue::PlaceOco(
    const types::OcoRequest& request) {
    ClearLastPendingPlacement(this);
    std::lock_guard lock(mMutex);
    // Checked as its limit order, counting as two orders: both rest, though
    // only one can fill. For a buy OCO, the stop price is above the limit
    // price, so use the higher price as the worst-case notional.
    types::OrderRequest limit;
    limit.symbol =
        types::NormalizeSymbol(request.symbol).value_or(request.symbol);
    limit.side = request.side;
    limit.type = types::OrderType::kLimit;
    limit.quantity = request.quantity;
    limit.limit_price = request.side == Side::kBuy
                            ? std::max(request.limit_price, request.stop_price)
                            : request.limit_price;
    if (auto admitted = Admit(limit, 2); !admitted) {
        return std::unexpected(admitted.error());
    }
    auto placed = mVenue->PlaceOco(request);
    if (!placed) {
        if (IsAckMismatch(placed.error())) {
            HaltSymbolLocked(limit.symbol, placed.error().message);
        } else if (placed.error().MayHaveTakenEffect()) {
            types::OcoRequest norm_oco = request;
            norm_oco.symbol = limit.symbol;
            std::optional<PendingPlacement> pending =
                mVenue->ReportsPendingPlacements()
                    ? mVenue->LastPendingPlacement()
                    : std::optional<PendingPlacement>(
                          BuildPendingOcoPlacement(norm_oco, mClock()));
            if (pending) {
                const std::uint64_t id = mOrders->RememberPending(*pending);
                HoldEntryLocked(limit.symbol, id, placed.error().message);
                SetLastPendingPlacement(this, std::move(*pending));
            }
        }
        return placed;
    }
    std::optional<std::string> bad = CheckAcknowledgement(placed->limit);
    if (!bad) {
        bad = CheckAcknowledgement(placed->stop);
    }
    if (!bad && placed->limit.order_id == placed->stop.order_id) {
        bad = "OCO limit and stop legs share order_id '" +
              placed->limit.order_id + "'";
    }
    if (bad) {
        spdlog::error("risk: {} OCO acknowledgement mismatch on {}: {}",
                      mVenue->Name(), limit.symbol, *bad);
        std::string cancelled_id;
        for (const auto* leg : {&placed->limit, &placed->stop}) {
            if (!leg->order_id.empty() && leg->order_id != cancelled_id &&
                types::IsActive(leg->state)) {
                cancelled_id = leg->order_id;
                if (auto cancelled = mVenue->CancelOrder(leg->order_id);
                    !cancelled) {
                    spdlog::warn(
                        "risk: could not cancel mismatched OCO leg {}: {}",
                        leg->order_id, cancelled.error().ToString());
                }
            }
        }
        HaltSymbolLocked(limit.symbol, *bad);
        return std::unexpected(AckMismatchError(mVenue->Name(), *bad));
    }
    mOrders->RememberOrder(placed->limit.order_id, limit.symbol);
    mOrders->RememberOrder(placed->stop.order_id, limit.symbol);
    return placed;
}

types::Result<bool> RiskGatedVenue::ReducesHeldEntryLocked(
    const types::OrderRequest& request, types::Timestamp now, bool& caught_up,
    std::optional<std::vector<types::Position>>& cached_positions) {
    if (request.side == Side::kSell && !mLimits.shorts) {
        // Without shorts a sale cannot add to a position (the venue refuses
        // what is not held), so an exit always passes, even when the holdings
        // cannot be read.
        return true;
    }
    if (!caught_up) {
        if (auto caught = CatchUpFills(now)) {
            caught_up = true;
        } else {
            spdlog::warn(
                "risk: could not read fills while checking unanswered-order "
                "hold: {}",
                caught.error().ToString());
        }
    }
    if (const auto it = mHeldEntries.find(request.symbol);
        it == mHeldEntries.end() || it->second.empty()) {
        return true;
    }
    const auto price = ReferencePriceFor(request.symbol, now);
    Decimal long_held;
    Decimal short_held;
    if (caught_up || mCounting) {
        for (const auto& pos : mPnl.Positions()) {
            const types::Symbol sym =
                types::NormalizeSymbol(pos.symbol).value_or(pos.symbol);
            if (sym == request.symbol) {
                if (pos.quantity.Sign() > 0) {
                    if (!IsDustLocked(request.symbol, pos.quantity, price)) {
                        long_held = std::max(long_held, pos.quantity);
                    }
                } else if (mLimits.shorts && pos.quantity.Sign() < 0) {
                    short_held = std::max(short_held, -pos.quantity);
                }
            }
        }
    }
    const bool already_reduces =
        request.side == Side::kSell ? request.quantity <= long_held
                                    : request.quantity <= short_held;
    if (already_reduces) {
        return true;
    }
    std::optional<types::Error> pos_error;
    if (!cached_positions) {
        auto fetched = mVenue->GetPositions();
        if (fetched) {
            cached_positions = std::move(*fetched);
        } else {
            pos_error = fetched.error();
        }
    }
    if (cached_positions) {
        for (const auto& pos : *cached_positions) {
            const types::Symbol sym =
                types::NormalizeSymbol(pos.symbol).value_or(pos.symbol);
            if (sym == request.symbol) {
                if (pos.quantity.Sign() > 0) {
                    if (!IsDustLocked(request.symbol, pos.quantity, price)) {
                        long_held = std::max(long_held, pos.quantity);
                    }
                } else if (pos.quantity.Sign() < 0) {
                    short_held = std::max(short_held, -pos.quantity);
                }
            }
        }
    }
    if (request.side == Side::kSell) {
        if (request.quantity <= long_held) {
            return true;
        }
        if (!mLimits.shorts && short_held.IsZero()) {
            if (const auto parts = types::SplitSymbol(request.symbol);
                parts && parts->quote.has_value()) {
                auto balances = mVenue->GetBalances();
                if (!balances) {
                    return Reject("could not read balances: " +
                                  balances.error().ToString());
                }
                for (const auto& bal : *balances) {
                    if (bal.asset == parts->base && bal.total.Sign() > 0 &&
                        !IsDustLocked(request.symbol, bal.total, price)) {
                        long_held = std::max(long_held, bal.total);
                    }
                }
            }
        }
        if (request.quantity <= long_held) {
            return true;
        }
    } else if (request.quantity <= short_held) {
        return true;
    }
    if (pos_error) {
        return Reject("could not read positions: " + pos_error->ToString());
    }
    return false;
}

types::Result<void> RiskGatedVenue::Admit(const types::OrderRequest& request,
                                          std::size_t orders) {
    const types::Timestamp now = mClock();

    if (request.quantity.Sign() <= 0) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "order quantity must be positive");
    }
    SlotRiskState* slot = FindSlot(request.symbol);
    const auto slot_prefix = [slot]() -> std::string {
        return (slot && !slot->label.empty()) ? "slot " + slot->label + ": "
                                              : "";
    };
    const auto& allowed_symbols =
        (slot && !slot->overrides.allowed_symbols.empty())
            ? slot->overrides.allowed_symbols
            : mLimits.allowed_symbols;
    if (!allowed_symbols.empty() &&
        !allowed_symbols.contains(request.symbol)) {
        return Reject("symbol " + request.symbol + " is not allowed");
    }

    const auto sym_halt = mHaltedSymbols.find(request.symbol);
    const bool symbol_halted = sym_halt != mHaltedSymbols.end();

    // Watching catches up on the fills, and may close positions (and halt)
    // before this order is judged.
    std::optional<std::string> blocked;
    bool caught_up = false;  // the fills are applied to mPnl
    const bool counting = mHasLossCounting;
    if (counting) {
        auto watched = Watch(now);
        // Halted, an exit can still pass on the venue's position alone.
        if (!watched && !mHalted && !symbol_halted) {
            return Reject("could not work out the losses: " +
                          watched.error().ToString());
        }
        caught_up = watched.has_value();
    }
    if (IsClosingLocked(request.symbol, now)) {
        const auto& active = mClosing.at(request.symbol);
        if (request.side == active.side) {
            return Reject("position in " + request.symbol +
                          " is already being closed");
        }
        blocked = "position in " + request.symbol + " is already being closed";
    }
    const auto held_entry_it = mHeldEntries.find(request.symbol);
    const bool entry_held =
        held_entry_it != mHeldEntries.end() && !held_entry_it->second.empty();
    std::optional<std::vector<types::Position>> cached_positions;
    if (entry_held) {
        auto reduces_entry_hold = ReducesHeldEntryLocked(
            request, now, caught_up, cached_positions);
        if (!reduces_entry_hold) {
            return std::unexpected(reduces_entry_hold.error());
        }
        if (!*reduces_entry_hold) {
            return Reject("unanswered order on " + request.symbol +
                          " has not settled yet");
        }
    }
    // Points to the notice-day tracker when blocked by a reached loss limit.
    std::optional<std::chrono::sys_days>* notice_day = nullptr;
    if (mHalted) {
        blocked = "trading is halted";
    } else if (symbol_halted) {
        blocked =
            "symbol " + request.symbol + " is halted: " + sym_halt->second;
    } else if (counting) {
        if (auto losses = Losses(now)) {
            blocked = std::move(losses->reason);
            if (losses->limit_reached) {
                notice_day = &mLossNoticeDay;
            }
        }
    }
    if (!blocked && slot && slot->overrides.max_consecutive_losses &&
        slot->consecutive_losses >= *slot->overrides.max_consecutive_losses) {
        blocked =
            slot_prefix() + std::to_string(slot->consecutive_losses) +
            " consecutive losing sells (limit " +
            std::to_string(*slot->overrides.max_consecutive_losses) + ")";
        notice_day = &slot->loss_notice_day;
    }
    if (!blocked) {
        if (const auto stopped = mStopped.find(request.symbol);
            stopped != mStopped.end() && stopped->second == DayOf(now)) {
            blocked = "the position in " + request.symbol +
                      " reached its loss limit today";
        }
    }
    const auto max_quote_age = MaxQuoteAgeFor(request.symbol);
    if (!blocked && max_quote_age) {
        std::lock_guard lock(mPriceMutex);
        if (mStaleQuotes.contains(request.symbol)) {
            blocked = "no quotes for " + request.symbol + " for over " +
                      std::to_string(max_quote_age->count()) + " ms";
        }
    }
    if (mLimits.max_orders_per_day) {
        if (DayOf(now) != mOrderDay) {
            mOrderDay = DayOf(now);
            mOrdersToday = 0;
        }
        if (!blocked && mOrdersToday + orders > *mLimits.max_orders_per_day) {
            blocked = std::to_string(mOrdersToday) + " orders today (limit " +
                      std::to_string(*mLimits.max_orders_per_day) + ")";
        }
    }
    if (slot && slot->overrides.max_orders_per_day) {
        if (DayOf(now) != slot->order_day) {
            slot->order_day = DayOf(now);
            slot->orders_today = 0;
        }
        if (!blocked &&
            slot->orders_today + orders > *slot->overrides.max_orders_per_day) {
            blocked =
                slot_prefix() + std::to_string(slot->orders_today) +
                " orders today (limit " +
                std::to_string(*slot->overrides.max_orders_per_day) + ")";
            notice_day = &slot->orders_notice_day;
        }
    }

    // Holdings are needed to tell whether a blocked order reduces a position
    // and to size positions: the venue's, or what the gate has seen fill
    // since it started counting if that is more. A venue may report none
    // (Binance.US spot has no positions), and a halted gate must still let
    // the exit of what it bought through.
    const auto max_order_notional = MaxOrderNotionalFor(request.symbol);
    const auto max_position_notional = MaxPositionNotionalFor(request.symbol);
    const bool sizing = max_position_notional || mLimits.max_total_notional ||
                        mLimits.max_symbol_share;
    std::map<types::Symbol, Decimal> holdings;
    if (blocked || sizing) {
        if (!cached_positions) {
            auto fetched = mVenue->GetPositions();
            if (!fetched) {
                return Reject("could not read positions: " +
                              fetched.error().ToString());
            }
            cached_positions = std::move(*fetched);
        }
        auto caught = caught_up ? types::Result<void>{} : CatchUpFills(now);
        if (!caught && !blocked) {
            return Reject("could not read fills: " + caught.error().ToString());
        }
        if (!caught) {
            // Only an exit can pass now: the venue's position alone is safe
            // to sell against, and refusing would keep the position open.
            spdlog::warn(
                "risk: could not read fills, so only the venue's "
                "position counts as held: {}",
                caught.error().ToString());
        }
        holdings = Holdings(*cached_positions, caught.has_value(), now);
    }
    const auto found = holdings.find(request.symbol);
    const Decimal held = found != holdings.end() ? found->second : Decimal();
    const bool buy = request.side == Side::kBuy;
    const bool reduces = !buy ? request.quantity <= held
                              : mLimits.shorts && request.quantity <= -held;
    if (blocked && !reduces) {
        if (notice_day && *notice_day != DayOf(now)) {
            // Once a day: the strategy may try again at every bar.
            *notice_day = DayOf(now);
            util::Notice("risk: refusing orders that add to a position: " +
                         *blocked + " (exits still pass)");
        }
        return Reject(*blocked);
    }

    const bool check_slot_open =
        slot && slot->overrides.max_open_orders.has_value();
    std::vector<types::OrderStatus> open;
    if (blocked) {
        // An exit, as the order limits do not apply to it. Exits already
        // working count against what is held, so two cannot sell it twice;
        // if the open orders cannot be read, the position alone decides.
        auto fetched = mVenue->GetOpenOrders();
        if (!fetched) {
            spdlog::warn(
                "risk: could not read open orders while checking an exit: {}",
                fetched.error().ToString());
        } else {
            const Decimal working =
                OpenSideQuantity(request.symbol, *fetched, request.side);
            if (request.quantity + working > held.Abs()) {
                return Reject(*blocked + "; open orders already exit " +
                              working.ToString() + " of the " +
                              held.Abs().ToString() + " held");
            }
        }
    } else if (mLimits.max_open_orders || check_slot_open || sizing) {
        auto fetched = mVenue->GetOpenOrders();
        if (!fetched) {
            return Reject("could not read open orders: " +
                          fetched.error().ToString());
        }
        open = std::move(*fetched);
        if (mLimits.max_open_orders &&
            open.size() + orders > *mLimits.max_open_orders) {
            return Reject("already " + std::to_string(open.size()) +
                          " open orders (limit " +
                          std::to_string(*mLimits.max_open_orders) + ")");
        }
        if (check_slot_open) {
            std::size_t slot_open = 0;
            for (const auto& ord : open) {
                const types::Symbol ord_norm =
                    types::NormalizeSymbol(ord.symbol).value_or(ord.symbol);
                if (slot->symbols.contains(ord_norm)) {
                    ++slot_open;
                }
            }
            if (slot_open + orders > *slot->overrides.max_open_orders) {
                return Reject(
                    slot_prefix() + "already " + std::to_string(slot_open) +
                    " open orders (limit " +
                    std::to_string(*slot->overrides.max_open_orders) + ")");
            }
        }
    }

    // A position-reducing order that got past a halt skips the size limits;
    // it still counts towards the order rate.
    if (!blocked) {
        if (max_order_notional || sizing) {
            const auto price = PriceFor(request, now);
            if (!price || price->Sign() <= 0) {
                return Reject("no current price for " + request.symbol);
            }
            const Decimal notional = request.quantity * *price;
            if (max_order_notional && notional > *max_order_notional) {
                return Reject("order notional " + notional.ToString() +
                              " exceeds limit " +
                              max_order_notional->ToString());
            }
            // A buy adds to a long; with shorts, a sale past what is held
            // adds to a short. Other orders, a buy covering a short among
            // them, only reduce a position.
            const bool adds = !reduces && (buy || mLimits.shorts);
            if (adds && sizing) {
                if (auto sized =
                        CheckSize(request, *price, held, holdings, open, now);
                    !sized) {
                    return std::unexpected(sized.error());
                }
            }
        }
    }

    if (mLimits.max_orders_per_minute) {
        while (!mRecentOrders.empty() &&
               now - mRecentOrders.front() >= kRateWindow) {
            mRecentOrders.pop_front();
        }
        if (mRecentOrders.size() + orders > *mLimits.max_orders_per_minute) {
            return Reject("more than " +
                          std::to_string(*mLimits.max_orders_per_minute) +
                          " orders in the last minute");
        }
    }
    if (slot && slot->overrides.max_orders_per_minute) {
        while (!slot->recent_orders.empty() &&
               now - slot->recent_orders.front() >= kRateWindow) {
            slot->recent_orders.pop_front();
        }
        if (slot->recent_orders.size() + orders >
            *slot->overrides.max_orders_per_minute) {
            return Reject(
                slot_prefix() + "more than " +
                std::to_string(*slot->overrides.max_orders_per_minute) +
                " orders in the last minute");
        }
    }
    if (mLimits.max_orders_per_minute) {
        mRecentOrders.insert(mRecentOrders.end(), orders, now);
    }
    if (slot && slot->overrides.max_orders_per_minute) {
        slot->recent_orders.insert(slot->recent_orders.end(), orders, now);
    }
    if (mLimits.max_orders_per_day) {
        mOrdersToday += orders;
    }
    if (slot && slot->overrides.max_orders_per_day) {
        slot->orders_today += orders;
    }
    return {};
}

}  // namespace kestrel::trading
