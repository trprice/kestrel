#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/strategy/single_order_position.hpp"
#include "kestrel/strategy/strategy.hpp"
#include "kestrel/strategy/trade_side.hpp"
#include "kestrel/types/decimal.hpp"
#include "kestrel/types/market_hours.hpp"

namespace kestrel::strategy {

// The parameters are described in docs/strategies/noise-breakout.md.
struct NoiseBreakoutParams {
    enum class Direction { kBoth, kLong, kShort };

    types::Symbol symbol;
    types::Timeframe timeframe = types::Timeframe::kM5;
    // With risk_per_trade: the most units an entry buys or sells (zero: no
    // cap). Without: the units of every entry.
    types::Decimal quantity;
    // Quote asset risked per trade: an entry is sized so that its stop,
    // atr_stop ATRs away, loses this much (rounded down to the lot, capped
    // at quantity). Zero: quantity alone.
    types::Decimal risk_per_trade;
    Direction direction = Direction::kBoth;
    std::size_t sma_bars = 16;      // the rising (falling) average
    std::size_t breakout_bars = 8;  // the bars whose high (low) it closes past
    std::size_t er_bars = 20;       // the efficiency ratio's bars
    types::Decimal min_er{40, 2};   // 0.40: the ratio must exceed it
    std::size_t noise_days = 14;    // the noise area's sessions
    std::size_t atr_bars = 14;      // the simple ATR's bars
    types::Decimal atr_stop{2, 0};  // the stop, ATRs from the entry price
    types::Decimal trail_atr{35, 1};  // the trail, ATRs from the best price
    // Signal bars ending from this long after the regular session's open to
    // this long before its close (09:40 to 15:00 on a full US day) can
    // enter; the position is closed when a bar ending this long before the
    // close (15:55) closes.
    std::size_t entry_after_open_minutes = 10;
    std::size_t entry_before_close_minutes = 60;
    std::size_t exit_before_close_minutes = 5;
    // Bars kept for the indicators; zero: DefaultWarmupBars().
    std::size_t warmup_bars = 0;
};

// noise_days + 2 regular US sessions of `timeframe` bars (390 minutes each),
// so the noise area has noise_days sessions before today with a session to
// spare for one passed over; at least the bar indicators' own need. 1,248
// for 5-minute bars and noise_days = 14. Other markets set warmup_bars.
std::size_t DefaultNoiseBreakoutWarmup(const NoiseBreakoutParams& params);
// The fewest bars the bar indicators need (not the noise area, whose need
// depends on the market's sessions): warmup_bars may not be fewer.
std::size_t MinimumNoiseBreakoutWarmup(const NoiseBreakoutParams& params);

// A trend breakout out of Zarattini, Aziz and Barbon's noise area on
// intraday bars, long and short, one trade a day; how it trades is described
// in docs/strategies/noise-breakout.md.
//
// On each bar of the regular session ending inside the entry window, with no
// trade yet that session, it enters long at market when
//   ER(er_bars) > min_er, close > SMA(sma_bars) > SMA(sma_bars) a bar ago,
//   close > the high of the breakout_bars bars before, and
//   close > the noise area's upper band,
// and short on the mirror image. The indicators see regular-session bars
// only. The stop rests at the venue atr_stop simple ATRs (at the signal)
// from the price paid, and at each bar's close moves to trail_atr ATRs (at
// that bar) from the best price since the entry when that is tighter. A bar
// ending exit_before_close_minutes before the close (or the session-closing
// hook, whichever comes first) closes the position at market.
//
// The trade in progress, its stop and trail, and the session last traded
// are saved (Requirements::state) and taken up again after a restart.
class NoiseBreakout : public Strategy {
   public:
    // Throws std::invalid_argument for parameters out of range.
    explicit NoiseBreakout(NoiseBreakoutParams params);

    std::string_view Name() const override { return "noise_breakout"; }
    Requirements Needs() const override;
    void OnStart(Context& context) override;
    void OnBar(Context& context, const types::Symbol& symbol,
               types::Timeframe timeframe, const types::Bar& bar) override;
    void OnFill(Context& context, const types::Fill& fill) override;
    void OnOrderUpdate(Context& context,
                       const types::OrderStatus& status) override;
    void OnSessionOpen(Context& context) override;
    void OnSessionClosing(Context& context, types::Timestamp close) override;
    void OnStop(Context& context) override;
    std::optional<std::map<types::Symbol, types::Decimal>> HeldPositions()
        const override {
        return std::map<types::Symbol, types::Decimal>{
            {mParams.symbol, mPosition.SignedHeld()}};
    }
    bool BusyWithOrders() const override { return mPosition.Busy(); }
    bool ContinuesAccount() const override { return true; }

   private:
    LogContext Log(Context& context) const {
        return context.Log().WithDefault("symbol", mParams.symbol);
    }
    std::string StateKey() const {
        return "noise_breakout/" + mPosition.NormalizedSymbol();
    }

    // The regular session `t` falls in, if any.
    std::optional<types::MarketHours::Session> SessionAt(
        types::Timestamp t) const;
    // The window's bars that open inside a regular session, oldest first.
    std::span<const types::Bar> SessionBars(std::span<const types::Bar> bars);

    // The entry check on a flat bar; sends the entry when it passes.
    void LookForEntry(Context& context, std::span<const types::Bar> bars,
                      const types::Bar& bar,
                      const types::MarketHours::Session& session);
    // The units for an entry with `atr`: risk_per_trade over the stop's
    // distance, capped at quantity; or quantity. Zero for none.
    types::Decimal EntryQuantity(Context& context,
                                 const types::Decimal& atr) const;
    // At a session's first bar: notes a futures roll since the last
    // session; it and the next session take no entry (mRollSession).
    void NoteContract(Context& context,
                      const types::MarketHours::Session& session);
    // Moves the stop to the trail when that is tighter.
    void Trail(Context& context, std::span<const types::Bar> bars,
               const types::Bar& bar);
    // Sets the stop from the price paid (atr_stop entry ATRs away).
    void StopFromEntry(Context& context);
    // Hands mStop (in the trade's terms) to the position as a market price.
    void PlaceStop(Context& context);
    // Whether now is outside the session of the trade's signal
    // (mTradedSession): after its close, or in a later session.
    bool FromEarlierSession(Context& context) const;
    // Whether a session after `session` (a regular one) is under way, its
    // pre-market included when the market's hours are extended.
    bool LaterSessionBegun(Context& context,
                           const types::MarketHours::Session& session) const;
    // Closes the position at market (`why` for the log).
    void Close(Context& context, const char* why);
    // Takes up what the position reports: entered or exited.
    void Apply(Context& context, SingleOrderPosition::Change change);

    // Saves the trade (or, flat, the session last traded).
    void SyncState(Context& context);
    // With a saved paper account: saves what the entry about to be placed
    // would open, so that a crash between its fill and SyncState leaves
    // enough to take the position up.
    void SaveEntry(Context& context);
    // With a saved paper account: the newest bar the saved trade has seen,
    // and after a restart the trail over the bars since.
    void NoteLastBar(Context& context, nlohmann::json& json) const;
    void TrailMissedBars(Context& context, types::Timestamp last);

    NoiseBreakoutParams mParams;
    SingleOrderPosition mPosition;
    std::shared_ptr<const types::MarketHours> mRegular;
    std::vector<types::Bar> mSessionBars;  // SessionBars' copy

    bool mReady = false;  // the saved state was read (or there is none)
    bool mInPosition = false;
    // The side of the trade signalled or held; prices in the trade's terms
    // are this side's (TradeSide::Price).
    TradeSide mSide;
    types::Decimal mEntryAtr;  // the ATR at the signal
    // The stop and the best price since the entry, in the trade's terms
    // (negated for a short); mBest is unset until a bar has closed in the
    // trade.
    std::optional<types::Decimal> mStop;
    std::optional<types::Decimal> mBest;
    // The start (epoch seconds) of the session last traded: one entry a
    // session, and the session a trade belongs to (it is closed in any
    // other).
    std::int64_t mTradedSession = 0;
    // An exit did not go out; it is sent again at the next bar or open.
    bool mExitDue = false;
    // The closing window (or the exit bar) has begun this session: no new
    // entry, and an entry still filling is closed once it fills.
    bool mClosing = false;
    bool mStateDirty = false;
    // NoiseAreaOf found too few sessions with a full window: logged once.
    bool mWarnedWarmup = false;
    // Futures rolls (Context::Contract): the contract at the last session
    // seen and that session's start; the sessions still to skip after a
    // roll, and the session being skipped. The first two sessions on a new
    // contract take no entry, as the tested rule skipped the day the front
    // contract changed and the day after (the indicators mix two contracts).
    std::string mContract;
    std::int64_t mContractSession = 0;
    int mRollSkipsLeft = 0;
    std::int64_t mRollSession = 0;
};

}  // namespace kestrel::strategy
