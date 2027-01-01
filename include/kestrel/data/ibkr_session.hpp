#pragma once

// One API connection to a running TWS or IB Gateway (see ibkr_protocol.hpp):
// a TCP socket, the handshake, and a reader thread that routes each reply to
// the request whose id it carries.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "kestrel/data/ibkr_protocol.hpp"
#include "kestrel/types/error.hpp"

namespace kestrel::data::ibkr {

// Error codes that are notices, not failures: IBKR's 2100-2199 (market data
// farm connection status and the like), 10090 (part of the market data
// asked for needs a subscription; the rest still streams) and 10167 (delayed
// data is shown in place of live data the account has no subscription for).
bool IsNotice(int code);

// The Kestrel error for an IBKR error message, with the code kept as the
// provider code.
types::Error ToError(const ErrorMessage& error);

class Session {
   public:
    struct Options {
        std::string host = "127.0.0.1";
        int port = 4002;  // IB Gateway's paper port by default
        int client_id = 1;
        std::chrono::milliseconds connect_timeout{10'000};
    };

    // What to do with the replies to one request. All run on the reader
    // thread, must be quick, and must not call Close(), Unregister() or the
    // Request*/Ping methods (those are refused on the reader thread).
    struct Handlers {
        // Every message whose request id is this one, except errors.
        std::function<void(const Message&)> on_message;
        // An error naming this request (notices go to the log instead).
        std::function<void(const ErrorMessage&)> on_error;
        // The connection closed, or the gateway lost the request (error
        // 1101: reconnected to IBKR with subscriptions lost); no more
        // replies will come.
        std::function<void(const types::Error&)> on_disconnect;
        // A notice naming this request (logged too), such as 2188: the
        // historical data is delayed.
        std::function<void(const ErrorMessage&)> on_notice = {};
        // The gateway lost touch with IBKR (error 1100), or has it back with
        // the request kept (1102): what came before it may be out of date.
        std::function<void(const ErrorMessage&)> on_connection = {};
    };

    // Connects, completes the handshake and starts the API, then waits for
    // the gateway's first order id and account list (it sends both once the
    // session is ready). Fails if the gateway is not listening, speaks an
    // older protocol than ibkr::kMinServerVersion, or is not ready within the
    // timeout.
    static types::Result<std::unique_ptr<Session>> Connect(
        const Options& options);

    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Closes the socket and joins the reader thread; pending handlers get
    // on_disconnect. Not from a handler.
    void Close();

    bool Connected() const { return mConnected.load(); }
    int ServerVersion() const { return mServerVersion; }
    // Comma-separated account ids the session can see. Not to be logged.
    const std::string& Accounts() const { return mAccounts; }
    // The first order id the gateway gave this session (NextValidId). Order
    // ids are separate from request ids: Kestrel places no orders yet.
    std::int64_t FirstOrderId() const { return mFirstOrderId; }

    // A request id not yet used on this session.
    std::int32_t NextRequestId() { return mNextRequestId.fetch_add(1); }

    // Routes replies for `req_id` to `handlers` until Unregister. Register
    // before sending the request.
    void Register(std::int32_t req_id, Handlers handlers);
    // Stops routing replies for `req_id`, waiting for a handler that is
    // running now to return. Not from a handler.
    void Unregister(std::int32_t req_id);

    // Sends a Protocol Buffers request. Thread-safe.
    types::Result<void> Send(int message_id, std::string_view body);

    // Every contract matching `contract`, or kNotFound when none does.
    types::Result<std::vector<ContractData>> RequestContractDetails(
        const Contract& contract, std::chrono::milliseconds timeout);

    // The bars of a one-off historical request (keep_up_to_date must be
    // false; the request id is filled in). An empty result when the gateway
    // says the query returned no data.
    // Sets `*delayed` (when given) to whether the gateway said the data is
    // delayed (notice 2188: no market data subscription), so the newest bar
    // may be cut short at the delayed data's edge.
    types::Result<std::vector<HistoricalBar>> RequestHistoricalData(
        HistoricalDataRequest request, std::chrono::milliseconds timeout,
        bool* delayed = nullptr);
    // Asks the gateway for its time and waits for the answer: a gateway that
    // is connected but frozen does not answer.
    types::Result<void> Ping(std::chrono::milliseconds timeout);

   private:
    explicit Session(int fd);
    void ReadLoop();
    void Dispatch(const Message& message);
    void Disconnected(const types::Error& error);
    // Gives every registered request on_disconnect and forgets it. Requires
    // mDispatchMutex.
    void EndRequests(const types::Error& error);
    // kInternal when called on the reader thread, where waiting for a reply
    // would block the thread that reads it.
    types::Result<void> RefuseOnReader(std::string_view what) const;

    int mFd = -1;
    int mServerVersion = 0;
    std::string mAccounts;
    std::int64_t mFirstOrderId = 0;
    std::mutex mPingMutex;
    std::condition_variable mPingCv;
    std::uint64_t mPingAnswers = 0;  // CurrentTime messages received
    std::atomic<bool> mConnected{false};
    std::atomic<std::int32_t> mNextRequestId{1};
    std::mutex mSendMutex;
    std::mutex mHandlersMutex;
    std::mutex mDispatchMutex;  // held while a handler runs
    std::unordered_map<std::int32_t, std::shared_ptr<Handlers>> mHandlers;
    FrameReader mFrames;
    std::thread mReader;
    // The reader's id, set by the reader itself: read without touching
    // mReader, which Close() joins.
    std::atomic<std::thread::id> mReaderId{};
    std::once_flag mCloseOnce;
};

}  // namespace kestrel::data::ibkr
