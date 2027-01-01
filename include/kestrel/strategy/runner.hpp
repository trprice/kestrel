#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "kestrel/data/data_source.hpp"
#include "kestrel/data/feed_watch.hpp"
#include "kestrel/strategy/strategy.hpp"
#include "kestrel/trading/risk_gate.hpp"
#include "kestrel/trading/trade_log.hpp"
#include "kestrel/trading/trading_venue.hpp"

namespace kestrel::trading {
class OrderLatencyStats;
class PaperTradingVenue;
}  // namespace kestrel::trading

namespace kestrel::strategy {

class OrderTracker;
class RunRecorder;

// One strategy of a multi-slot Runner ([[strategies]]). Slots share the data
// source, venue and risk gate but not symbols or base assets, and one slot's
// quote asset may not be another's base (ETH/BTC beside BTC/USD): Begin()
// refuses that, as the asset would be one slot's cash and the other's
// position at once, which the reserved-cash overlay and CheckHoldings cannot
// tell apart (see TODO.md, Known limitations).
struct RunnerSlot {
    std::string label;
    std::unique_ptr<Strategy> strategy;
    trading::RiskLimits risk_overrides;
    std::shared_ptr<trading::TradeLog> trade_log;
};

struct RunnerOptions {
    // When set, the strategy gets a RiskGatedVenue with these limits instead
    // of the venue itself, fed with prices from the bars and quotes. The
    // quotes are streamed for it even when the strategy takes only bars (and
    // likewise for a trade_log's marks): bar closes alone would leave a loss
    // limit up to a bar behind the market. The strategy does not see them,
    // and the gate takes them only while the data source's hours are open:
    // the hours the strategy's bars cover.
    std::optional<trading::RiskLimits> risk;
    // How often Run() asks the venue for new fills and for changes to the
    // strategy's orders; zero turns polling off.
    std::chrono::milliseconds fill_poll_interval{1000};
    // The poll period instead while a venue's execution stream
    // (TradingVenue::StreamExecutions) reports `live = true`: the poll is then
    // only a backstop for updates the push missed (on top of immediate
    // catch-ups on `live = true` transitions, and `catch_up = true` notices,
    // which poll once fill_poll_interval has passed since the last poll;
    // while `live` is false or not yet confirmed, fill_poll_interval applies).
    // Zero turns the periodic backstop off while keeping transition and
    // `catch_up` polls active; leaving it off live is unsafe because a silent
    // drop before disconnect detection would go uncaught.
    std::chrono::milliseconds fill_backstop_interval{30'000};
    // When set, every fill and a P&L snapshot per symbol every pnl_interval
    // (zero: only at the end) go to this log; see RunRecorder. Run() only:
    // Drain-driven runs (backtests) get the fills but no periodic snapshots.
    std::shared_ptr<trading::TradeLog> trade_log;
    // Handed to a strategy whose Requirements::state asks for one
    // (Context::State). Null: none.
    std::shared_ptr<StateStore> state_store;
    // [paper] account: where what goes with the saved account is kept (the
    // risk gate's counters, and through Context::AccountState the
    // strategies' trades). Null for every other run.
    std::shared_ptr<StateStore> account_state;
    // The paper venue continues a saved account (false for one just opened):
    // strategies get it as Context::ResumedAccount, and the recorded P&L goes
    // on from its realized P&L, so it counts from when it was opened.
    bool account_resumed = false;
    // How long the start of a resumed run waits, while the market is open,
    // for a first quote of each symbol of the run, so that a stop the
    // price passed, or an exit that fell due, while nothing ran fills as the
    // strategy starts and not a bar later.
    std::chrono::milliseconds resume_quote_wait{std::chrono::seconds(10)};
    std::chrono::milliseconds pnl_interval{60'000};
    // With a trade_log, the venue's response times are stored in windows of
    // this length (zero: not at all); see RunRecorder::RecordLatency.
    std::chrono::milliseconds latency_interval{0};
    // Where the figures come from; null means the HTTP statistics.
    std::function<std::vector<types::EndpointLatency>()> latency_source;
    // Where order-side figures come from; null uses this runner's own
    // OrderLatencyStats.
    std::function<std::vector<types::OrderLatency>()> order_latency_source;
    // With a trade_log: brings the account's fills (account_fills) up to date
    // every account_sync_interval and once more as the run ends, on a thread
    // of the recorder's, so trading never waits for the venue; a failure is
    // logged, never fatal (see RunRecorder::SyncAccountFills). CreateRunner
    // sets it on recorded live runs, bound to the run's own venue instance.
    // Empty, or a zero interval: never.
    using AccountSync = types::AccountSync;
    AccountSync account_sync;
    std::chrono::milliseconds account_sync_interval{std::chrono::hours(1)};
    // Monotonic clock for timing order_ack and cancel_ack; null uses
    // std::chrono::steady_clock::now.
    std::function<std::chrono::steady_clock::time_point()> steady_clock;
    // How long before a session closes Strategy::OnSessionClosing is called.
    // Must be positive: at the close itself orders are already refused, so a
    // lead under 1 ms is taken as 1 ms.
    std::chrono::milliseconds session_closing_lead{std::chrono::minutes(5)};
    // Run() only, for a strategy that takes quotes: a symbol with no quote
    // for this long while the market is open is logged as stale (once, and
    // again when quotes come back). Closed time does not count, so a quiet
    // night or weekend is not stale. Zero turns it off.
    std::chrono::milliseconds stale_quote_warning{std::chrono::minutes(2)};
    // Run() only, when the runner takes quotes (for the strategy, the paper
    // venue, the risk gate or the recorder): no quote for any symbol for this
    // long while the regular market is open is logged as an error, so the
    // alerts send it (once, and at info when quotes come back): the stream is
    // down, not just one symbol quiet (extended hours are thin enough to go
    // minutes without a quote). Zero turns it off.
    std::chrono::milliseconds quote_stream_down{std::chrono::minutes(5)};
    // Run() only: a daily (or longer) bar that has not come this long after
    // it closed is logged as an error (once per series, and at info when its
    // bars come back): the bar stream may be down. A day with no regular
    // session has no bar to wait for, and a series the warm-up found no bar
    // for is not checked (there is no last bar to count from). Long enough for
    // Schwab's daily candle, fetched 2 minutes after the day and then every
    // 5 (see SchwabDataSource), to come a little late without an alert.
    // Shorter bars are not checked: on a market that closes, one with no
    // trade in its last minute closes only with the next trade. Zero turns
    // it off.
    std::chrono::milliseconds late_bar_error{std::chrono::minutes(30)};
    // Run() only: warns when a live venue timestamp is more than this far
    // ahead of (local clock behind) or behind (local clock ahead, where a
    // fill stamped more than Runner::kFillStartLead before the start is
    // missed by the fill poll and the loss count) the local receipt time, and
    // logs when timestamps return within it. Zero turns it off.
    std::chrono::milliseconds clock_skew_warning{std::chrono::seconds(5)};
    // End() cancels the orders open on the strategy's symbols that would open
    // or add to a position (entries), and leaves those that close it (a
    // protective stop), so a position stays protected while nothing runs. It
    // then polls fills before OnStop, so an entry that filled first reaches
    // OnFill (where a strategy places its stop). See EntriesToCancel. `run`
    // sets it; a backtest does not.
    bool cancel_entries_on_stop = false;
    // At most this many bars wait in the queue; zero for no limit. A bar
    // arriving while it is full is dropped (and logged), and the backfill
    // fetches it from the data source once the strategy catches up and the
    // next bar of its series shows the gap, so bars stay in order and are
    // not lost while the source can serve them. Until that next bar comes (a
    // quiet market, the next session) the newest bar dropped is not seen,
    // nor its price by the risk gate; one dropped just before a stop is
    // lost, as is one the backfill cannot fetch. A backtest sets zero.
    std::size_t max_queued_bars = 1000;
    // Starting log context for the strategy and the runner. When its strategy
    // name is empty, the runner sets it to Strategy::Name(); when the strategy
    // trades one symbol and `symbol` is not set, Begin() adds symbol=<symbol>.
    LogContext log;
    // Live spot runs with a recorder, or with a risk gate when the strategy
    // may adopt (where GetPositions returns nothing; the factory sets it for a
    // gate only with Strategy::MayAdopt and a [database]): syncs the venue's
    // account_fills through `venue`, stamps `since` from `clock` once the sync
    // returns, and loads the rows with fill_time <= since, so Begin() can work
    // out the starting holdings' cost basis against GetBalances() for the
    // recorder's P&L without counting a fill twice (see
    // db::SyncAndLoadStartingFills). The risk gate counts only what fills
    // during the run, and what the strategy adopts at its start
    // (Strategy::AdoptedPositions), at the cost this works out (see
    // RiskGatedVenue::AdoptPositions); coins the strategy does not claim stay
    // outside it. A failure only warns. An empty function leaves
    // GetPositions as the only source of starting positions; one that returns
    // an empty `fills` vector (when no [database] is configured) still
    // reconciles the live wallet balances against an empty fill history.
    using StartingFills = types::StartingFills;
    using Clock = std::function<types::Timestamp()>;
    using StartingFillsLoader = std::function<types::Result<StartingFills>(
        trading::TradingVenue& venue, const Clock& clock)>;
    StartingFillsLoader starting_fills;
    // Configured universe symbols ([general] symbols) when broader than the
    // strategy's own symbols: LoadStartingBasis reconciles shared base assets
    // across them so coins bought on another configured pair (e.g. ZEC/USDT
    // beside a ZEC/USD strategy) keep that pair's claim on the wallet instead
    // of being valued again on the strategy's pair. Empty defaults to the
    // strategy's symbols.
    std::vector<types::Symbol> account_symbols;
    // Run() only: called once right before the event loop starts and at the
    // end of each pass through it (never in Drain()), so an external
    // heartbeat knows the strategy thread is still turning. While set, Pop()
    // waits at most max_idle_sleep even when nothing else is scheduled.
    std::function<void()> on_loop_turn;
    std::chrono::milliseconds max_idle_sleep{std::chrono::seconds(30)};
    // Run() only (skipped in Drain() backtests): how often to compare the
    // strategy's expected base-asset holdings against GetBalances() /
    // GetPositions() when no order is settling; zero turns it off.
    std::chrono::milliseconds holdings_check_interval{std::chrono::minutes(5)};
    // Fee slack (basis points of max(|expected|, |actual|)) added to lot_size
    // when reconciling spot pair holdings against the account; zero on
    // equities.
    types::Decimal holdings_fee_slack_bps{50, 0};
    // Consecutive GetOrder kNotFound answers for an active order no longer in
    // GetOpenOrders before logging an error and ending it with OnOrderUpdate
    // (under 1 is taken as 1).
    std::size_t missing_order_polls = 3;
    // Fill-poll passes without a new fill after an order is acknowledged as
    // kFilled before warning once and looking the order up with GetOrder:
    // ended with OnOrderUpdate if the venue answers kNotFound, waited for
    // (an error logged once) if it confirms the order filled.
    std::size_t overdue_fill_polls = 3;
    // Poll passes to hold new entries on a symbol and look for an order whose
    // PlaceOrder or PlaceOco failed with Error::MayHaveTakenEffect() before
    // logging an error, releasing the hold, and ending it with OnOrderUpdate
    // (under 1 is taken as 1).
    std::size_t unanswered_order_polls = 3;
    // Default quote asset for symbols without one (equities) in reserved-cash
    // accounting; empty derives from risk->default_quote_asset, else
    // PaperTradingVenue::DefaultQuoteAsset(), else "USD".
    std::string default_quote_asset;
    // When true (backtests), an uncaught runtime hook exception latches
    // HookError() with ErrorCategory::kInternal and stops Drain(). Otherwise
    // (`run`), it faults the strategy that threw, one slot or the only one:
    // no more of its hooks run, its venue and (with a risk gate) its symbols
    // refuse new orders, and its open entries are cancelled, while protective
    // stops, the risk gate's watch and any other slots carry on.
    bool fail_on_hook_exception = false;
};

// Which of `open` (the orders open on the venue) are entries, to cancel when a
// run stops: those on `symbols` that do not reduce the position. Held is the
// symbol's entry in `positions`, or else the base asset's total in `balances`
// left after positive entries in `positions` and closing orders kept on earlier
// symbols sharing that base asset (a spot venue reports no positions); nullopt
// for either means it could not be read, and then every sell is taken to reduce
// and every buy is an entry (a spot account cannot be short). Orders that
// reduce it (sells when long, buys when short) are kept while their remaining
// quantities fit within it, stops first, then oldest first, with the legs of
// one OCO (`OrderStatus::oco_id`) kept or cancelled together and their
// quantity counted once; the rest are entries too. `unprotected` lists each
// held position with no closing order kept, and each balance-derived base asset
// once (under its first symbol) when coins remain and no closing order was kept
// on any symbol of that base.
struct EntryCancels {
    std::vector<std::string> ids;
    std::vector<types::Symbol> unprotected;
    std::map<types::Symbol, types::Decimal> unprotected_quantities;
};
EntryCancels EntriesToCancel(
    const std::vector<types::OrderStatus>& open,
    const std::vector<types::Symbol>& symbols,
    const std::optional<std::vector<types::Position>>& positions,
    const std::optional<std::vector<types::Balance>>& balances);

// Drives one strategy: subscribes to what it asks for, then feeds the events
// to it one at a time on the thread that called Run().
//
// The data source delivers on its WebSocket thread, where a strategy must not
// block (it would stall the stream) and where Subscription::Stop() cannot be
// called. The callbacks therefore only enqueue; the strategy runs on the
// Run() thread, which is also free to call the venue over HTTP.
//
// Run() polls the venue on a poller thread of its own, so the strategy never
// waits for a poll's HTTP round trips (two of them, about 0.13 s each on
// Binance.US over an open connection): the poller
// queues what it finds as an event, and the fills and order changes are
// delivered on the Run() thread like everything else. A poll can therefore
// land between any two hooks, and a fill can be queued while the strategy is
// cancelling the order it belongs to. Drain() polls on the calling thread
// instead, so a backtest stays deterministic.
//
// Orders placed through the strategy's venue are remembered while they are
// active. The same poll checks them (GetOpenOrders, plus GetOrder for one that
// has left the open list) and delivers each change of state or filled quantity
// to OnOrderUpdate, ending with the closed state (or a synthesized kExpired
// update if the venue repeatedly answers kNotFound). No orders, no calls.
//
// Fills are delivered to OnFill once each. When the venue pushes executions
// (TradingVenue::StreamExecutions), its fills and order changes are queued as
// events like quotes and bars, so the strategy hears of a fill as soon as the
// venue reports it; once the stream reports `live = true`, the runner catches
// up over REST (if orders could already be out) and drops polling to
// fill_backstop_interval, falling back to fill_poll_interval whenever the
// stream is not yet live or reports `live = false`, and polling on
// `catch_up = true` as soon as fill_poll_interval has passed since the last
// poll (no faster than polling without a stream). Otherwise fills are found by
// polling TradingVenue::GetFills every fill_poll_interval. The poll starts
// kFillStartLead before the time Begin() ran, so a fill a venue whose clock is
// behind ours stamps before the start is not missed; a fill stamped before
// the start is delivered only if its order is one this run placed (an earlier
// run's or a manual order's is not, even on a venue that does not share its
// fills, nor one the strategy adopts with TrackOrder in OnStart). One whose
// order is not known at all yet, or whose ownership cannot be checked, is
// looked at again until kFillStartLead after the start, then dropped. A fill
// is recognised as a duplicate by its ID for kSeenFillHorizon behind the
// newest fill seen.
//
// With a risk gate, what the strategy reports having adopted at its start
// (Strategy::AdoptedPositions: adopt_holdings, market_maker's carried-over
// position), read once OnStart has run (or when it places its first order
// there, if that comes first), is counted by the gate beyond the venue's
// positions (RiskGatedVenue::AdoptPositions), at its cost from the replayed
// fill history (options.starting_fills, on a live spot venue), or else at
// the startup price, with a warning, as a loss before the start is then not
// counted.
//
// With options.trade_log the runner also records the fills it sees (as it
// polls them) and periodic P&L snapshots, valued at the last bar close or
// quote mid seen; the last poll before OnStop picks up late fills.
//
// Quotes are conflated per symbol: while one is queued for a symbol, newer
// quotes for it are merged into it (Quote::MergeFrom) instead of queueing
// behind it, so the strategy never sees a quote older than the last one that
// arrived, and a slow strategy cannot fall behind on quotes. Intermediate
// quotes are skipped. Queued bars are bounded by options.max_queued_bars: one
// arriving past it is dropped, and recovered by the gap backfill.
//
// On a market that closes (the data source's Hours), the strategy trades
// through a trading::SessionGatedVenue, which refuses orders while it is
// closed; Context::MarketOpen and CurrentOrNextSession say when it trades;
// and OnSessionOpen and OnSessionClosing are called as sessions open and
// near their close (Run() wakes for them; a Drain-driven run gets them when
// the driver advances its clock to NextSessionEvent()). The gap backfill
// skips a gap that is all closed time.
class Runner : private Context {
   public:
    // How far behind the newest fill seen the IDs of older ones are kept, to
    // drop a fill that arrives both pushed and polled. A pushed fill older
    // than that is dropped as stale (and logged).
    static constexpr std::chrono::minutes kSeenFillHorizon{10};
    // How far before the start the first fill poll and the risk gate's loss
    // count reach, for a venue whose clock is behind ours: a fill of an order
    // placed just after the start can be stamped before it. A constant, not
    // an option: clock_skew_warning (5 s) reports a clock off by more than a
    // few seconds, and one off by 30 s needs fixing (NTP), not a longer
    // reach. It must stay under kSeenFillHorizon.
    static constexpr std::chrono::seconds kFillStartLead{30};
    static_assert(kFillStartLead < kSeenFillHorizon);

    // `clock` may be called from the stream and poller threads as well as
    // Run()'s, so it must be thread-safe.
    Runner(std::shared_ptr<data::DataSource> data_source,
           std::shared_ptr<trading::TradingVenue> venue,
           std::unique_ptr<Strategy> strategy, RunnerOptions options = {},
           std::function<types::Timestamp()> clock = types::Now);
    Runner(std::shared_ptr<data::DataSource> data_source,
           std::shared_ptr<trading::TradingVenue> venue,
           std::vector<RunnerSlot> slots, RunnerOptions options = {},
           std::function<types::Timestamp()> clock = types::Now);
    ~Runner() override;

    // Begin(), then processes events until Stop(), then End(). Blocks.
    // Returns an error only if Begin() fails; once the loop is running,
    // problems are logged and the loop carries on. Call once.
    types::Result<void> Run();

    // Thread-safe, but not async-signal-safe (it takes a mutex): call it from
    // a watch thread, not a signal handler. Events already queued are
    // processed first. May be called before Run().
    void Stop();

    // Quotes merged into an already queued one instead of being delivered
    // separately. Thread-safe.
    std::size_t ConflatedQuotes() const;
    // Bars dropped because the queue was full (options.max_queued_bars).
    // Thread-safe.
    std::size_t DroppedBars() const;
    // Stream reconnects across the run's subscriptions (shared connections
    // counted once). Thread-safe.
    std::uint64_t StreamReconnects() const;
    // Whole-run order-side latency and clock-skew summary (empty on paper
    // runs and backtests). Thread-safe.
    std::vector<types::OrderLatency> OrderLatencySummary(
        bool reset = false) const;

    // The risk gate the strategy trades through, if options.risk was set; use
    // it to halt trading from outside the strategy.
    std::shared_ptr<trading::RiskGatedVenue> RiskGate() const { return mGate; }

    // Uncaught runtime hook error latched when options.fail_on_hook_exception
    // is true.
    const std::optional<types::Error>& HookError() const { return mHookError; }

    // The strategy's structured log context.
    const LogContext& Log() const override { return mLog; }

    // Sets the loop-turn callback and maximum idle sleep before Run() starts.
    void SetLoopCallback(
        std::function<void()> callback,
        std::chrono::milliseconds max_idle_sleep = std::chrono::seconds(30));

    // Run() in pieces, for a driver that supplies events itself on one thread
    // and wants deterministic processing (see backtest::RunBacktest).
    //
    // Begin() cancels every order open on the venue's symbols, subscribes,
    // loads the warmup bars and calls OnStart; it fails like Run() does, and
    // fails without starting if the cancel fails. The runner assumes it is in
    // sole control of the account's orders while it runs: an order it did not
    // place holds funds and can fill without the strategy or the risk gate
    // counting it. Drain() processes everything queued, then polls for
    // fills (always, whatever fill_poll_interval says) and repeats while that
    // finds new ones; it returns false if Stop() was called. End() closes the
    // streams and calls OnStop; it does nothing unless Begin() succeeded.
    types::Result<void> Begin();
    bool Drain();
    void End();
    // When the next session hook is due (or the session ends), for a driver
    // that advances a clock: set the clock to it and Drain(). Nullopt on a
    // market that never closes, or before Begin().
    std::optional<types::Timestamp> NextSessionEvent() const;
    // When OnTimer is next due (Requirements::timer_interval), likewise for a
    // driver: Drain() calls it once the clock has reached it. Nullopt
    // without a timer, or before Begin(). The timer ignores market sessions:
    // it ticks while the market is closed too. For the driving thread only.
    std::optional<types::Timestamp> NextTimer() const;

   private:
    class ScopedVenue;
    class SlotContext;
    struct RecorderRouter;

    struct StrategySlot {
        std::string label;
        std::unique_ptr<Strategy> strategy;
        trading::RiskLimits risk_overrides;
        std::shared_ptr<trading::TradeLog> trade_log;
        std::optional<std::int64_t> run_id;
        Requirements needs;
        std::vector<types::Symbol> symbols;
        std::set<types::Symbol> norm_symbols;
        LogContext log;
        std::shared_ptr<StateStore> state;
        std::shared_ptr<StateStore> account_state;
        std::shared_ptr<RunRecorder> recorder;
        std::shared_ptr<ScopedVenue> venue;
        std::unique_ptr<SlotContext> context;
        std::chrono::milliseconds timer_interval{0};
        std::optional<types::Timestamp> next_timer;
        bool faulted = false;
        bool gate_adopted = false;
    };
    struct BarEvent {
        types::Symbol symbol;
        types::Timeframe timeframe;
        types::Bar bar;
    };
    // Names the symbol whose pending quote (mPendingQuotes) is next; the
    // quote itself is filled in when the event is popped.
    struct QuoteEvent {
        types::Symbol symbol;
        types::Quote quote;
        std::optional<types::Timestamp> skew_exchange_time;
        types::Timestamp skew_received{};
        std::uint64_t reconnects = 0;
        bool skew_advanced = false;
    };
    struct ExecutionEvent {
        trading::ExecutionUpdate update;
        types::Timestamp received{};
        bool stream_live = false;
        types::Timestamp last_stream_live{};
        types::Timestamp last_stream_down{};
    };
    // What one poll found: fills (oldest first) and changed order states.
    struct PolledEvent {
        std::vector<types::Fill> fills;
        std::vector<types::OrderStatus> orders;
        bool fill_poll_ok = false;
        std::uint64_t fill_poll_seq = 0;
        types::Timestamp polled_at{};
    };
    struct FetchedFills {
        std::vector<types::Fill> fills;
        bool ok = false;
        std::uint64_t seq = 0;
        types::Timestamp polled_at{};
    };
    struct StopEvent {};
    using Event = std::variant<BarEvent, QuoteEvent, ExecutionEvent,
                               PolledEvent, StopEvent>;
    using Series = std::pair<types::Symbol, types::Timeframe>;
    using SteadyTime = std::chrono::steady_clock::time_point;

    void Push(Event event);
    void PushQuote(const types::Quote& quote);
    // A bar, unless options.max_queued_bars are queued already.
    void PushBar(BarEvent event);
    // Both require mMutex and a non-empty queue.
    Event TakeFront();
    // Waits for an event until `deadline` (forever if unset).
    std::optional<Event> Pop(std::optional<SteadyTime> deadline);
    std::optional<Event> TryPop();
    // Returns false for a StopEvent.
    bool Handle(const Event& event);

    struct StartupMark {
        types::Decimal price;
        // A live quote, or a bar closed within the last 15 minutes: good
        // enough to mark the recorder's P&L with until the first quote.
        bool fresh = false;
    };
    struct StartingBasis {
        types::Timestamp since;
        // What the venue reports (for the risk gate), and those reconciled
        // with account_fills and balances on spot (for the recorder).
        std::vector<types::Position> venue_positions;
        bool venue_positions_loaded = false;
        std::optional<std::vector<types::Balance>> balances;
        bool balances_failed = false;
        std::vector<types::Position> positions;
        // `positions` were replayed from account_fills (a live spot run with
        // a recorder or an adopting risk gate), rather than the venue's.
        bool replayed = false;
        std::map<types::Symbol, trading::ReconciledExcess> reconciled_excess;
        std::vector<std::string> seen_fill_ids;
        std::vector<std::pair<types::Symbol, StartupMark>> marks;
        std::set<types::Symbol> unpriceable_marks;
    };
    struct AdoptedCost {
        types::Decimal cost;
        types::Decimal history_quantity;
        types::Decimal startup_priced_quantity;
        std::optional<types::Decimal> startup_price;
        bool has_unpriced_excess = false;
    };
    // What the risk gate needs to count what the strategy adopts at its
    // start (AdoptForGate), worked out before OnStart.
    struct PendingAdoption {
        // What the venue's positions hold of each symbol: counted already.
        std::map<types::Symbol, types::Decimal> covered;
        // The reconciled cost of each symbol, when account_fills ran.
        std::map<types::Symbol, AdoptedCost> cost;
        // Else the startup price, for a symbol whose coin the account holds.
        std::map<types::Symbol, types::Decimal> price;
        bool replayed = false;
    };

    types::Result<void> Warmup();
    types::Result<StartingBasis> LoadStartingBasis(bool quote_stream);
    // Works out mPendingAdoption before OnStart, so AdoptForGate itself
    // calls neither the venue nor the data source. For a strategy that may
    // adopt (Strategy::MayAdopt) it also reads the starting balances into
    // `basis` if it has none, and prices each symbol whose coin the account
    // holds beyond the venue's position and the history does not price.
    PendingAdoption PrepareAdoption(StartingBasis& basis, bool quote_stream);
    // Gives the risk gate what the strategy adopted
    // (Strategy::AdoptedPositions) beyond the venue's positions, once per slot:
    // after OnStart, or at its first order if OnStart places one, so none of
    // the run's fills is counted before it. Runner thread only.
    void AdoptForGate();
    void AdoptForGateSlot(std::size_t slot_index);
    void InitVenuesAndSlots(std::shared_ptr<trading::TradingVenue> raw_venue);
    StrategySlot* FindSlot(std::string_view symbol);
    const StrategySlot* FindSlot(std::string_view symbol) const;
    StrategySlot* FindSlotForOrder(std::string_view symbol,
                                   const std::string& order_id);
    bool AnyMayAdopt() const;
    bool AnyRecorder() const;
    void FlushRecorders();
    // [paper] account: the risk gate's counters, kept with it. A crash loses
    // up to kCountersInterval of the order counts and the peak equity; the
    // fills since are counted from the account (ResumeCounters).
    static constexpr const char* kCountersKey = "risk_counters";
    static constexpr std::chrono::seconds kCountersInterval{5};
    types::Result<void> ResumeCounters(
        const std::vector<types::Position>& positions);
    void SaveCounters(bool now = false);
    // How often PaperTradingVenue::KeepAccount is called.
    static constexpr std::chrono::minutes kAccountKeepInterval{1};
    void KeepAccount();
    // What a position taken up is worth at the start: the newest price, or
    // the newest warmup bar's close.
    std::optional<types::Decimal> ResumedMark(
        const types::Symbol& symbol) const;
    // Takes the account up in mResumedAccount, once its quotes have come.
    void TakeResumedAccount();
    void CancelEntriesForSymbols(const std::vector<types::Symbol>& symbols,
                                 const LogContext& log, bool record_stop_dust);
    void RunHook(StrategySlot& slot, const char* hook,
                 const std::function<void()>& call);
    void FaultSlot(StrategySlot& slot, const char* hook,
                   const std::string& detail);
    std::optional<StartupMark> StartupReferencePrice(
        const types::Symbol& symbol, types::Timestamp now, bool quote_stream);
    void NoteLastPrice(const types::Symbol& symbol,
                       const types::Decimal& price);
    std::optional<types::Decimal> CurrentPriceFor(
        const types::Symbol& symbol) const;
    void HandleBar(const BarEvent& event);
    // Records the bar in its window and hands it to the strategy; ignores
    // bars at or before the newest one already seen (reconnect duplicates).
    // `newest`: false for a backfilled bar that a later one follows. The
    // close of such a bar, or of one that comes after the next has closed
    // too, or after a later quote, is no current price.
    void DeliverBar(const types::Symbol& symbol, types::Timeframe timeframe,
                    const types::Bar& bar, bool newest);
    // The poll's venue calls. Thread-safe, so the poller thread can make
    // them: they read the published fill cursor and the order tracker, and
    // touch nothing else of the runner's.
    FetchedFills FetchFills();
    std::vector<types::OrderStatus> FetchOrders();
    // Hands the strategy what a poll found that it has not seen; returns how
    // much. Run() thread only.
    std::size_t DeliverPolled(const PolledEvent& polled);
    // Fetches and delivers the fills on the calling thread; returns how many.
    std::size_t PollFills();
    // Hands one fill to the strategy (and the recorder) unless it was seen
    // before; returns whether it did.
    bool DeliverFill(
        const types::Fill& fill,
        std::optional<types::Timestamp>* earliest_unverified = nullptr);
    void NoteFillTime(types::Timestamp fill_time);
    void CommitFillCursor(
        const std::optional<types::Timestamp>& earliest_unverified);
    void RecordBaseFill(const types::Fill& fill);
    bool HasQueuedExecutions() const;
    types::Result<std::map<std::string, types::Decimal>> ReadAccountHoldings(
        bool include_shorts);
    void CheckHoldings(types::Timestamp now);
    // Hands a pushed fill and order change to the strategy.
    void HandleExecution(const ExecutionEvent& event);
    // Subscribes to the venue's executions, if it pushes them.
    void SubscribeExecutions();
    // PollFills, then the order changes, on the calling thread; returns how
    // much they delivered.
    std::size_t Poll();
    // The poller thread: polls at fill_backstop_interval while the execution
    // stream is live or fill_poll_interval otherwise, waking immediately on
    // stream liveness transitions and catch-up requests. StopPoller() ends and
    // joins it; it is safe to call when no poller runs.
    void StartPoller();
    void StopPoller();
    // End(), with options.cancel_entries_on_stop.
    void CancelEntries();
    // Runs a strategy hook, logging instead of propagating an exception.
    void Guarded(const char* hook, const std::function<void()>& call);
    // Calls the session hooks that are due at `now`, moving to the next
    // session once one has ended. StartSessions does the first check.
    void StartSessions(types::Timestamp now);
    void CheckSession(types::Timestamp now);
    // Calls OnTimer if it is due.
    void CheckTimer(types::Timestamp now);
    // Adopts a restriction the calendar learned of since mSession was read.
    void RefreshSession(types::Timestamp now);
    // Takes in the quotes that have arrived, and logs the quote streams that
    // have gone quiet while the market is open (options.stale_quote_warning)
    // and pauses entries in them (max_quote_age). Run() thread only.
    void CheckQuoteFeeds(types::Timestamp now);
    // Records a watched symbol's quote in mQuoteArrivals. Called on the quote
    // stream's thread before the paper venue sees the quote, so a fill it
    // causes is never handled before the quote itself is counted.
    void NoteQuoteArrival(const types::Quote& quote);
    void NoteQuoteClockSkew(const QuoteEvent& event);
    void NoteExecutionClockSkew(const types::Fill& fill,
                                types::Timestamp received);
    void RecordClockSkewSample(std::string_view source,
                               types::Timestamp exchange_time,
                               types::Timestamp received, bool is_quote);
    std::uint64_t CountActiveReconnectsLocked() const;
    // When the bar after `last` (of `timeframe`) is due: its close, plus
    // options.late_bar_error. Nullopt for a series not checked (see
    // RunnerOptions::late_bar_error).
    std::optional<types::Timestamp> BarDue(const types::Bar& last,
                                           types::Timeframe timeframe) const;
    // Logs the daily bars that are late (options.late_bar_error). Run()
    // thread only.
    void CheckBarFeeds(types::Timestamp now);
    // The earliest BarDue of a series not reported late.
    std::optional<types::Timestamp> NextBarDue() const;
    // The quote stream (options.quote_stream_down) and CheckBarFeeds, at
    // most once a second. Run() thread only.
    void CheckStreams(types::Timestamp now);
    // options.session_closing_lead, at least 1 ms.
    std::chrono::milliseconds Lead() const {
        return std::max(mOptions.session_closing_lead,
                        std::chrono::milliseconds(1));
    }

    // Context
    types::Timestamp Now() const override { return mClock(); }
    trading::TradingVenue& Venue() override { return *mVenue; }
    types::Result<types::SymbolInfo> SymbolInfo(
        const types::Symbol& symbol) override {
        return mData->GetSymbolInfo(symbol);
    }
    std::span<const types::Bar> Bars(const types::Symbol& symbol,
                                     types::Timeframe timeframe) const override;
    bool MarketOpen() const override { return mHours->IsOpen(mClock()); }
    StateStore* State() override { return mState.get(); }
    StateStore* AccountState() override {
        return mSlots.empty() ? nullptr : mSlots.front().account_state.get();
    }
    const trading::PaperAccountState* ResumedAccount() const override {
        return mResumedAccount ? &*mResumedAccount : nullptr;
    }
    std::optional<types::Quote> PaperQuote(
        const types::Symbol& symbol) const override;
    std::optional<types::MarketHours::Session> CurrentOrNextSession()
        const override {
        return mHours->CurrentOrNext(mClock());
    }
    std::shared_ptr<const types::MarketHours> Hours() const override {
        return mHours;
    }
    std::string Contract(const types::Symbol& symbol) const override {
        return mData->Contract(symbol);
    }
    void TrackOrder(const types::OrderStatus& order) override;

    std::optional<trading::PaperAccountState> mResumedAccount;
    types::Timestamp mCountersSaved{};
    types::Timestamp mAccountKept{};
    std::string mSavedCounters;
    bool mCountersFailing = false;

    std::shared_ptr<data::DataSource> mData;
    std::shared_ptr<const types::MarketHours> mHours;
    // The session hooks (Run() thread only): the session open at the last
    // check, or the next one, and which of its hooks have been called. The
    // open counts as called for a session already open at Begin().
    std::optional<types::MarketHours::Session> mSession;
    bool mOpenCalled = false;
    bool mClosingCalled = false;
    // Context::State: the store, when the strategy asked for one.
    std::shared_ptr<StateStore> mState;
    // Whether the strategy asked for quotes. When it did not, any that come
    // are the runner's own, streamed for the risk gate and the recorder, and
    // OnQuote is not called.
    bool mStrategyQuotes = false;
    // The stale-quote check (Run() thread only): when each quoted symbol's
    // last quote came (or the run began), and which are reported stale. For
    // a strategy that takes quotes, or a symbol with a max_quote_age.
    struct QuoteTimes {
        types::Timestamp seen;
        // The last by which both a buy and a sell had a price: feeds send the
        // bid and the ask apart, and after a gap one side is not enough.
        types::Timestamp usable;
    };
    std::map<types::Symbol, QuoteTimes> mLastQuote;
    // The same as the quote thread notes it, under mMutex; its symbols are
    // fixed by Begin().
    struct QuoteArrival {
        QuoteTimes times;
        std::optional<std::chrono::milliseconds> max_age;
        // Whether there is a price to buy at, and one to sell at: it has
        // come since the last gap, and no whole book since was without it.
        bool buy = false;
        bool sell = false;
    };
    std::map<types::Symbol, QuoteArrival> mQuoteArrivals;
    // When the last quote taken while the market was open came.
    std::map<types::Symbol, types::Timestamp> mQuotedAt;
    std::set<types::Symbol> mStaleQuotes;
    // Those the risk gate has been told are stale (RiskLimits::max_quote_age).
    std::set<types::Symbol> mGateStale;
    // Whether the quote stream as a whole is down (options.quote_stream_down):
    // noted on the stream's thread, checked on Run()'s. Null when the runner
    // streams no quotes or the check is off.
    std::unique_ptr<data::FeedWatch> mQuoteFeed;
    // When the venue is a PaperTradingVenue, the runner's quote stream also
    // feeds its book (OnQuote), so a paper run opens one quote stream rather
    // than two.
    std::shared_ptr<trading::PaperTradingVenue> mPaper;
    std::shared_ptr<trading::OrderLatencyStats> mOrderLatency;
    std::shared_ptr<std::atomic<bool>> mLiveSkewSampling;
    std::shared_ptr<trading::RiskGatedVenue> mGate;  // null without risk
    std::shared_ptr<OrderTracker> mTracker;
    std::shared_ptr<RecorderRouter> mRecorderRouter;
    std::shared_ptr<RunRecorder> mRecorder;  // first recorder, if any
    // Underlying venue before wrapping, and the OrderTracker-wrapped venue.
    std::shared_ptr<trading::TradingVenue> mRawVenue;
    std::shared_ptr<trading::TradingVenue> mVenue;
    std::vector<StrategySlot> mSlots;
    std::map<types::Symbol, std::size_t> mSymbolToSlot;
    bool mMultiSlot = false;
    std::string mDefaultQuoteAsset = "USD";
    std::string mClientTag4;
    std::shared_ptr<std::atomic<std::uint64_t>> mNextClientSeq;
    std::optional<types::Error> mHookError;
    const RunnerOptions mOptions;
    std::function<void()> mOnLoopTurn;
    std::chrono::milliseconds mMaxIdleSleep{std::chrono::seconds(30)};
    std::function<types::Timestamp()> mClock;
    // Set in the constructor (and in Begin() before any stream or poller
    // starts), so the poller and stream threads can log with it without
    // calling into the strategy or taking a lock.
    LogContext mLog;
    std::vector<types::Symbol> mSymbols;

    mutable std::mutex mMutex;  // guards the members below
    std::condition_variable mWake;
    std::deque<Event> mEvents;
    // Quotes waiting in mEvents, by symbol: at most one QuoteEvent per symbol
    // is queued, and it takes the quote from here when popped.
    struct PendingQuote {
        types::Quote quote;
        std::optional<types::Timestamp> skew_exchange_time;
        types::Timestamp skew_received{};
        std::uint64_t reconnects = 0;
        bool skew_advanced = false;
    };
    std::map<types::Symbol, PendingQuote> mPendingQuotes;
    std::map<types::Symbol, types::Decimal> mLastPrices;
    const data::Subscription* mQuoteSub = nullptr;
    std::vector<const data::Subscription*> mActiveStreams;
    std::uint64_t mFinishedStreamReconnects = 0;
    std::size_t mConflated = 0;
    std::size_t mQueuedBars = 0;   // BarEvents in mEvents
    std::size_t mDroppedBars = 0;  // ever
    std::size_t mDropping = 0;     // dropped since the queue was last full

    // The poller thread, and what wakes or stops it.
    void NoteStreamExecution(const trading::ExecutionUpdate& update);
    std::chrono::milliseconds CurrentPollInterval();
    std::thread mPoller;
    std::mutex mPollerMutex;
    std::condition_variable mPollerWake;
    bool mPollerStop = false;               // guarded by mPollerMutex
    bool mStoppingExecutions = false;       // guarded by mPollerMutex
    bool mSubscribingExecutions = false;    // guarded by mPollerMutex
    bool mStreamLive = false;               // guarded by mPollerMutex
    types::Timestamp mLastStreamLive{};     // guarded by mPollerMutex
    types::Timestamp mLastStreamDown{};     // guarded by mPollerMutex
    bool mLiveTransitionCatchUp = false;    // guarded by mPollerMutex
    bool mVenueCatchUp = false;             // guarded by mPollerMutex
    bool mPendingPreStart = false;          // guarded by mPollerMutex
    std::uint64_t mPendingPreStartGen = 0;  // guarded by mPollerMutex
    // mFillCursor in milliseconds since the epoch, for FetchFills to read on
    // the poller thread.
    std::atomic<std::int64_t> mPublishedCursor{0};
    std::atomic<bool> mHasPendingUnverified{false};
    std::atomic<std::uint64_t> mNextFillPollSeq{1};

    // Touched only on the thread driving the strategy (mPushed and mRunStart
    // are set in Begin(), before the poller starts, and only read after).
    bool mBegun = false;
    bool mPushed = false;  // the venue pushes executions
    std::map<Series, std::vector<types::Bar>> mBars;
    // The series reported late (options.late_bar_error), and when the
    // quote stream and the bars were last checked. Run() thread only.
    std::set<Series> mLateBars;
    std::optional<types::Timestamp> mLastStreamCheck;
    // NextBarDue, kept up to date as bars come and are reported late, once
    // Run() watches the streams (a backtest never does).
    std::optional<types::Timestamp> mNextBarDue;
    bool mWatchingStreams = false;
    std::uint64_t mReportedReconnects = 0;
    struct QuoteSkewBaseline {
        types::Timestamp exchange_time;
        std::uint64_t reconnects = 0;
    };
    std::map<types::Symbol, QuoteSkewBaseline> mLastQuoteExchangeTime;
    std::set<types::Symbol, std::less<>> mSkewedSymbols;
    bool mExecSkewed = false;
    types::Timestamp mLastExecSkewReceived{};
    int mWarnedSkewSign = 0;  // +1 local ahead, -1 local behind, 0 clear
    std::size_t mWindowSize = 1;
    std::map<Series, std::size_t> mSeriesWindow;
    // When Begin() ran; a fill before it counts only if its order is known.
    types::Timestamp mRunStart;
    // mRunStart - kFillStartLead: where the fill poll starts.
    types::Timestamp mFillWindowStart;
    types::Timestamp mFillCursor;   // published cursor for GetFills
    types::Timestamp mMaxFillTime;  // newest verified/ignored fill time seen
    std::optional<types::Timestamp> mPendingUnverified;
    std::vector<types::Fill> mHeldPushedFills;
    std::uint64_t mLastFillPollSeq = 0;
    // Fill IDs seen, by fill time, kept for kSeenFillHorizon behind the cursor.
    std::map<std::string, types::Timestamp> mSeenFills;

    struct BaseAssetInfo {
        std::vector<types::Symbol> symbols;
        bool is_pair = false;
    };
    std::map<std::string, BaseAssetInfo> mBaseAssets;
    std::map<std::string, std::size_t> mBaseToSlot;
    std::set<std::string> mBaseHasHeld;
    std::map<std::string, types::Decimal> mHoldingsStart;
    std::map<std::string, types::Decimal> mUnadoptedBase;
    std::map<std::string, types::Decimal> mNetBaseFills;
    std::map<std::string, std::size_t> mHoldingsDriftStrikes;
    std::optional<types::Timestamp> mLastHoldingsCheck;
    bool mReconcileHoldings = false;
    bool mHoldingsBaselineReady = false;
    std::map<types::Symbol, types::SymbolInfo> mSymbolInfos;
    std::vector<std::string> mStopDust;
    // Set in Begin() for AdoptForGate, until it has run. Touched only on the
    // thread driving the strategy (OnStart, and order calls made in it).
    std::optional<PendingAdoption> mPendingAdoption;
    std::optional<std::size_t> mCurrentOnStartSlot;
    // OnStart is running: an order TrackOrder takes over then that this run
    // did not place is adopted (OwnedOrders::NoteAdopted).
    bool mInOnStart = false;

    // Last: destroyed first, so no callback outlives the members above.
    std::vector<std::unique_ptr<data::Subscription>> mSubscriptions;
};

}  // namespace kestrel::strategy
