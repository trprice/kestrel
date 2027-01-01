# Interactive Brokers

`provider = "ibkr"` takes futures market data from Interactive Brokers
through a running TWS or IB Gateway, for paper runs on contracts such as NQ.
Kestrel does not place orders at IBKR yet: `mode = "live"` is refused, and
paper orders fill in Kestrel's paper venue against IBKR's quotes.

Source: `include/kestrel/data/ibkr_protocol.hpp`, `ibkr_session.hpp` and
`ibkr_data_source.hpp`, with their `src/data/` files. Example configs:
`config/ibkr.example.toml` (data only) and
`config/ibkr-nq-noise-breakout.example.toml` (the NQ `noise_breakout`
paper run, in index points).

**Status:** tested against a fake gateway in gtest (`ibkr_*_test.cpp`).
Against IBKR's own gateway (IB Gateway 10.50.1l, paper login, December 18
2026), the connection, the contract lookup and delayed quotes (`stream`)
work, and so do fetched bars, about 15 minutes late without a subscription.
Live quotes are refused without one (error 354, retried with backoff).
Streamed bars are not checked yet: they need the subscription.

## What it needs

- **IB Gateway (or TWS) 10.50.1 or later**, running and logged in. IBKR
  requires these versions from December 15 2026; they speak API version 226
  and up, the only versions Kestrel accepts.
- **The API enabled** in the gateway's settings (Configure, Settings, API),
  with "Read-Only API" off later for orders, and the socket port matching
  `[ibkr] port`: 4002 for IB Gateway's paper login and 4001 for its live
  login (7497 and 7496 on TWS).
- **A market data subscription** on the live user for live data, shared with
  the paper user. For CME futures that is "CME Real-Time (NP,L1)". IBKR
  requires $500 of equity plus the subscription's cost, and the Market Data
  API Acknowledgement signed in Client Portal. Until then,
  `market_data = "delayed"` gives quotes 15 to 20 minutes late (`stream`),
  for checking the connection. Without a subscription IBKR serves historical
  bars about 15 minutes late (notice 2188, "Up-to-the-second historical data
  requires additional subscription"), whatever `market_data` says: `bars`
  and other fetches work, but the newest bars are missing. That data ends
  mid-bar, so when the gateway says it is delayed (or `market_data =
  "delayed"`), the newest bar fetched is dropped if it ended within the last
  30 minutes: it may be cut short, and a later fetch has it whole. (This
  relies on the notice coming before the data's end, as it does.) A bar stream would
  deliver nothing (every bar it saw would have closed before it started), so
  `stream-bars` and `run` refuse delayed mode. With `market_data = "live"`
  and no subscription, a bar stream that the gateway tells its bars are
  delayed (notice 2188) logs a warning and delivers none of them: they would
  be stale and cut short.
- **A weekly login.** The gateway restarts itself daily ("Auto restart") but
  asks for a manual login with two-factor authentication once a week. Kestrel
  reconnects by itself after each restart.

## How it talks to the gateway

Kestrel has its own client for IBKR's socket protocol; it does not use
IBKR's API library. After a text handshake (`API\0` and the version range
`v226..228`), every message is a 4-byte length, a 4-byte message id (IBKR's
id plus 200) and a Protocol Buffers body. Kestrel encodes and decodes the
dozen messages it uses with a small codec of its own, using the field numbers
and message ids of IBKR's published protocol; nothing is generated from
IBKR's schema files, which are GPL-licensed.

One connection (`ibkr::Session`) carries every request, with a reader thread
that routes each reply to its request by id. Gateway notices (codes 2100-2199,
such as the market data farm status, and 10167, delayed data shown) are
logged, not treated as failures.

## Contracts and the roll

A Kestrel symbol is a futures root (`NQ`, `ES`). The data source asks for
every contract of the root on `[ibkr] exchange` and uses the one expiring
soonest whose last trading day is more than `roll_days_before_expiry` days
away (8 by default; NQ and ES volume moves to the next contract about then).
Other listings under the same symbol (for some roots, Trade at Settlement
contracts with their own trading class) are skipped: when any contract's
trading class is the symbol, only those are considered. (A root whose
outright trading class differs from its symbol, such as `EUR` for the euro's
`6E`, is not filtered, and two listings expiring the same day are told
apart only by contract id; NQ and ES are not affected.) It looks again
when the cached contract enters that window, and a running
stream checks each day and moves to the next contract at the roll (a roll is
not counted as a reconnect). The tick size is
the contract's minimum tick (0.25 for NQ). The contract multiplier is not
used yet: positions and P&L are in index points, as in the NQ backtests.

The data source reports the contract it is on (`DataSource::Contract`,
`NQH7`, say), so a strategy can tell a roll: `noise_breakout` takes no entry
in the first two sessions on a new contract.

`GetBars` fetches the current contract's history only, so a range older than
that contract's life comes back short. Bars from before a roll and after it
are from different contracts, and their prices differ by the spread between
them.

## Market data

- **`GetBars`**: IBKR's historical bars (`TRADES`), intraday timeframes from
  `1m` to `8h`, fetched backwards from the end of the range in pages of up to
  about 5,000 bars. A window with no bars (a weekend and a holiday can be
  longer than a 1-minute page) is stepped over; four empty windows in a row
  end the fetch. Requests are paced to IBKR's limits for historical data:
  at most 60 in any ten minutes and at least 0.5 s apart. A pacing violation
  (error 162) is waited out once (15 s), then comes back as `kRateLimit`.
  Bar streams' requests count against the same limits, and a bar stream
  waits at least 15 s before sending an identical request again, as IBKR
  requires.
- **Regular hours only** (`extended_hours = false`): IBKR's regular hours for
  CME futures run from 09:30 to 17:00 New York, and on past an early close,
  so both `GetBars` and `StreamBars` keep only the bars that open inside
  `Hours()`' 09:30-16:00 session (to 13:00 on an early close). The bars
  then agree with the session the strategy trades: 78 five-minute bars a
  day, as its warm-up and indicators expect, with none from the evening
  hour. A bar longer than the session's last stretch (an `8h` bar opening
  at 09:30) still holds IBKR's whole bar.
- **`StreamBars`**: one keep-up-to-date historical request per symbol. The
  gateway updates the forming bar every 4 to 6 seconds; a bar is delivered
  when the next bar's first update arrives, or 15 seconds after its end
  without one (the last bar of the session, or a quiet market). A late update
  to a bar already delivered is ignored. Because the gateway's updates are
  some seconds apart, a streamed bar may miss its last few seconds of trading
  and differ slightly from the same bar fetched later (not yet checked
  against IBKR's gateway). Bars are taken to be one timeframe long: with
  regular hours only, `1h` and longer bars that the session's close cuts short
  are delivered after the grace instead of at the close.
- **`StreamQuotes`**: streaming top of book (bid, ask, their sizes, the last
  trade and its time), each update merged into the symbol's latest quote.
  Delayed tick types are read the same way. When a side of the book empties
  (IBKR sends a price of -1, as in a halt or CME's daily break), its price
  and size are cleared, not kept as if current. Each quote carries the whole
  book (`Quote::full_book`), so the side is cleared where quotes are merged
  too (the paper venue, the runner's queue). Quotes stored with `--store`
  do not keep that mark: replayed, an empty side keeps the price before it.
  A size tick for an empty side, or one repeating the size already known, is
  not delivered. The gateway sends a snapshot's bid and ask as separate
  ticks, so for a moment the new bid can meet the old ask: a quote with the
  bid at or above the ask is held back until the other side's tick uncrosses
  it (in trading, CME's book cannot stay locked or crossed). An update with
  a trade is delivered even then, with the book as last delivered, so a
  book left crossed for longer (a pre-open auction) holds back no trade and
  offers no impossible book to fill against.
- **`Hours()`**: the US equity session, 09:30 to 16:00 New York time (the
  regular session the NQ strategies trade), or 07:00 to 20:00 with
  `extended_hours = true`. CME's nearly round-the-clock futures session is not
  modelled yet: with `extended_hours = true`, the 17:00-18:00 daily break
  counts as open. The paper venue, told there is no bid or ask then, does not
  fill a market order at the last trade: one that must reserve money is
  refused, and any other waits for its side to come back. Overnight bars
  (20:00-07:00) are streamed
  but fall outside the hours, so the runner does not backfill gaps there.

Both streams reconnect with backoff (1 s, doubling to 60 s) when the gateway
drops the connection, and resubscribe. A bar stream delivers the bars that
closed while it was away, from the new subscription's history, so a
reconnect or a roll loses no bar. Until it has delivered one, it delivers
the bars in the history that closed after the stream was started (one
that closed while it was subscribing, or while it was away before its first
bar); bars that closed before it started are left to the caller's backfill.
At a roll, the symbols that did not roll are asked for again too, so the
stream waits out the 15 s resend gap first. They also subscribe again when the
gateway reports that its own link to IBKR came back with the subscriptions
lost (error 1101) or kept (error 1102), since a kept one sends only what
changes. When the gateway reports the link lost (error 1100), the data source
drops its quote book and the bar then forming, so that bar is not delivered cut
short: the history asked for afterwards has it whole, with any that closed
meanwhile. A bar that closes after the link fails, but before the gateway
reports the failure, can still be short. The paper venue can still fill at
the last quote it was sent until that quote is older than `[risk]
max_quote_age_ms` or, with no limit set, until a new one replaces it.
An error on a stream's own request (no market data permission, another
session taking the market data, a pacing violation) ends it, and it
subscribes again with the same backoff; a subscription that ends within a
minute counts as a failure, so the delay grows. Error 10090 (part of the
data needs a subscription) is only logged, since the rest keeps coming. The
symbols of one stream are subscribed together: an error on one symbol's
request ends and renews all of them, so a symbol that keeps failing (no
market data permission for it) leaves the others with gaps of up to the
backoff. A stream subscribes only once every symbol's contract is found, and cancels
anything it sent when a subscription fails part way. The connection has TCP
keepalive, so a gateway host that disappears without closing it is noticed
in about a minute. A gateway that keeps the connection open but stops
answering is caught when a request times out: Kestrel pings it, and closes
the connection when the ping goes unanswered too, so the next request
connects again.

Stream callbacks run on the stream's own thread, never the connection's
reader thread, with no lock held, so a callback may call the data source
(`GetBars`, `GetSymbolInfo`). Updates wait in a queue while a callback runs,
so a callback that blocks for long holds back that stream's later updates
(and the queue grows) without stalling the connection or other streams. A request made from the reader thread itself
(only possible from a reply handler inside the session code) is refused
rather than left waiting for a reply that thread would have to read.

## Market data rules

IBKR's data is licensed for the account holder's own trading. Storing it
locally is allowed; showing it to others, or publishing anything built from
it, is not.
