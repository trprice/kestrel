#pragma once

// Market data from Interactive Brokers through a running TWS or IB Gateway
// (see ibkr_session.hpp). Built for futures: a Kestrel symbol such as "NQ" is
// the root, traded as its front contract on the configured exchange, rolling
// to the next contract a set number of days before expiry.
//
// History comes from the gateway's historical bars (paced to IBKR's limits:
// no more than 60 requests in ten minutes); live bars from its keep-up-to-date
// bar updates, each bar delivered once it closes; quotes from its streaming
// top of book. Both streams reconnect with backoff when the gateway restarts
// (it does daily) and resubscribe.

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/data/data_source.hpp"
#include "kestrel/data/ibkr_protocol.hpp"
#include "kestrel/data/ibkr_session.hpp"
#include "kestrel/types/market_hours.hpp"
#include "kestrel/util/retry.hpp"

namespace kestrel::data {

class IbkrDataSource final : public DataSource {
   public:
    using Clock = std::function<types::Timestamp()>;

    struct Options {
        ibkr::Session::Options session;
        std::string venue = "ibkr";
        std::string sec_type = "FUT";
        std::string exchange = "CME";
        std::string currency = "USD";
        // Days before the front contract's last trading day on which the
        // next contract becomes the one used. NQ and ES volume moves about 8
        // days before expiry.
        int roll_days_before_expiry = 8;
        // Include bars and quotes outside the regular 09:30-16:00 New York
        // session (CME's electronic hours). Hours() follows the same choice.
        bool extended_hours = false;
        // kDelayed works without a market data subscription (CME data is 10
        // minutes late), for checking the connection.
        ibkr::MarketDataType market_data_type = ibkr::MarketDataType::kLive;
        std::chrono::milliseconds request_timeout{60'000};
        // How long after a bar's end it is closed without the next bar's
        // first update (the gateway updates the forming bar every 4-6 s).
        std::chrono::milliseconds bar_close_grace{15'000};
        // How often a stream checks for bars to close by the clock.
        std::chrono::milliseconds stream_tick{1'000};
        // IBKR's historical data pacing: at most this many requests in ten
        // minutes, and at least this long between two.
        int history_requests_per_window = 60;
        std::chrono::milliseconds history_window{600'000};
        std::chrono::milliseconds history_spacing{500};
        // IBKR refuses an identical historical request within 15 s: a bar
        // stream waits this long before sending its requests again.
        std::chrono::milliseconds history_resend_gap{15'000};
        util::RetryPolicy reconnect{.max_attempts = 0,
                                    .initial_delay =
                                        std::chrono::milliseconds(1'000),
                                    .multiplier = 2.0,
                                    .max_delay =
                                        std::chrono::milliseconds(60'000),
                                    .jitter = 0.2};
        Clock clock = types::Now;
        util::Sleeper sleep = util::DefaultSleep;
    };

    // The contract a symbol maps to now.
    struct ResolvedContract {
        ibkr::Contract contract;
        ibkr::ContractDetails details;
        std::chrono::year_month_day last_trade_date{};
        types::Decimal tick_size;
    };

    explicit IbkrDataSource(Options options);
    ~IbkrDataSource() override;

    std::string_view Name() const override;

    types::Result<std::vector<types::Bar>> GetBars(
        const types::Symbol& symbol, types::Timeframe timeframe,
        types::Timestamp start, types::Timestamp end) override;

    types::Result<std::unique_ptr<Subscription>> StreamQuotes(
        const std::vector<std::string>& symbols,
        QuoteCallback callback) override;

    types::Result<std::unique_ptr<Subscription>> StreamBars(
        const std::vector<std::string>& symbols, types::Timeframe timeframe,
        BarCallback callback) override;

    types::Result<types::SymbolInfo> GetSymbolInfo(
        const types::Symbol& symbol) override;

    std::shared_ptr<const types::MarketHours> Hours() const override;
    // The contract last resolved for `symbol` (its local symbol, "NQH7"):
    // the one its bars and quotes come from. Empty before the first lookup.
    std::string Contract(const types::Symbol& symbol) const override;

    // The contract `symbol` trades as today (front month, before its roll).
    types::Result<ResolvedContract> Resolve(const types::Symbol& symbol);

    // State shared with the subscriptions, which may outlive this object.
    struct Core;

   private:
    std::shared_ptr<Core> mCore;
};

namespace ibkr {

// IBKR's bar size for a timeframe ("5 mins"), or kUnsupported.
types::Result<std::string> BarSize(types::Timeframe timeframe);

// A bar as Kestrel stores it, from the gateway's (with format_date 2).
types::Result<types::Bar> ToBar(const HistoricalBar& bar);

// The contract to use on `today` among `candidates` (every expiry of one
// root): the one expiring soonest whose last trading day is more than
// `roll_days` away. kNotFound when none is.
types::Result<std::size_t> PickFrontContract(
    const std::vector<ContractData>& candidates,
    std::chrono::year_month_day today, int roll_days);

}  // namespace ibkr

}  // namespace kestrel::data
