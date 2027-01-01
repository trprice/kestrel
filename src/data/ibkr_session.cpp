#include "kestrel/data/ibkr_session.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstring>

namespace kestrel::data::ibkr {

using types::ErrorCategory;
using types::MakeError;
using types::Result;

namespace {

using Clock = std::chrono::steady_clock;

types::Error NetworkError(std::string message) {
    return types::Error{ErrorCategory::kNetwork, std::move(message),
                        std::nullopt, std::nullopt, std::nullopt};
}

std::string Lower(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

int RemainingMs(Clock::time_point deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - Clock::now());
    return static_cast<int>(std::max<std::int64_t>(0, left.count()));
}

// Connects a TCP socket to host:port within the deadline.
Result<int> ConnectSocket(const std::string& host, int port,
                          Clock::time_point deadline) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    const std::string service = std::to_string(port);
    if (int rc = ::getaddrinfo(host.c_str(), service.c_str(), &hints, &found);
        rc != 0) {
        return MakeError(ErrorCategory::kNetwork,
                         "IBKR: cannot resolve " + host + ": " +
                             ::gai_strerror(rc));
    }
    std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> addresses(
        found, ::freeaddrinfo);
    std::string last_error = "no address";
    for (const addrinfo* a = found; a != nullptr; a = a->ai_next) {
        const int fd =
            ::socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) {
            last_error = std::strerror(errno);
            continue;
        }
        const int flags = ::fcntl(fd, F_GETFL, 0);
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int rc = ::connect(fd, a->ai_addr, a->ai_addrlen);
        if (rc != 0 && errno == EINPROGRESS) {
            pollfd p{fd, POLLOUT, 0};
            const int ready = ::poll(&p, 1, RemainingMs(deadline));
            if (ready == 1) {
                int so_error = 0;
                socklen_t len = sizeof(so_error);
                ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len);
                rc = so_error == 0 ? 0 : -1;
                errno = so_error;
            } else {
                rc = -1;
                if (ready == 0) {
                    errno = ETIMEDOUT;
                }
            }
        }
        if (rc == 0) {
            ::fcntl(fd, F_SETFL, flags);  // back to blocking
            int one = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            // A gateway host that vanishes without closing the connection
            // (power loss, a dropped NAT entry) is noticed in about a
            // minute: probes after 30 s idle, every 10 s, 3 unanswered.
            int idle = 30;
            int interval = 10;
            int count = 3;
            ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
            ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
            ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval,
                         sizeof(interval));
            ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
            return fd;
        }
        last_error = std::strerror(errno);
        ::close(fd);
    }
    return MakeError(ErrorCategory::kNetwork,
                     "IBKR: cannot connect to " + host + ":" + service + " (" +
                         last_error +
                         "); is TWS or IB Gateway running with the API "
                         "enabled on that port?");
}

Result<void> SendAll(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const auto sent = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(
                NetworkError(std::string("IBKR: send failed: ") +
                             std::strerror(errno)));
        }
        bytes.remove_prefix(static_cast<std::size_t>(sent));
    }
    return {};
}

// Reads the next frame body before the deadline (used during the handshake,
// before the reader thread starts).
Result<std::string> ReadFrame(int fd, FrameReader& frames,
                              Clock::time_point deadline) {
    std::array<char, 4096> buffer{};
    while (true) {
        auto body = frames.Next();
        if (!body) {
            return std::unexpected(body.error());
        }
        if (*body) {
            return std::move(**body);
        }
        pollfd p{fd, POLLIN, 0};
        const int rc = ::poll(&p, 1, RemainingMs(deadline));
        if (rc == 0) {
            return MakeError(ErrorCategory::kTimeout,
                             "IBKR: the gateway did not complete the API "
                             "handshake in time (is it logged in?)");
        }
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(NetworkError(
                std::string("IBKR: poll failed: ") + std::strerror(errno)));
        }
        const auto n = ::recv(fd, buffer.data(), buffer.size(), 0);
        if (n == 0) {
            return std::unexpected(NetworkError(
                "IBKR: the gateway closed the connection during the "
                "handshake (is the client id already in use, or this host "
                "not a trusted IP?)"));
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(NetworkError(
                std::string("IBKR: recv failed: ") + std::strerror(errno)));
        }
        frames.Append(std::string_view(buffer.data(), static_cast<std::size_t>(n)));
    }
}

// A one-off request answered by messages and ended by an End message or an
// error, waited for on the calling thread.
template <typename T>
struct Pending {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    T value{};
    std::optional<types::Error> error;

    void Finish(std::optional<types::Error> e = std::nullopt) {
        {
            std::lock_guard lock(mutex);
            if (done) {
                return;
            }
            done = true;
            error = std::move(e);
        }
        cv.notify_all();
    }

    Result<T> Wait(std::chrono::milliseconds timeout, std::string_view what) {
        std::unique_lock lock(mutex);
        if (!cv.wait_for(lock, timeout, [&] { return done; })) {
            return MakeError(ErrorCategory::kTimeout,
                             "IBKR: no answer to the " + std::string(what) +
                                 " request in time");
        }
        if (error) {
            return std::unexpected(*error);
        }
        return std::move(value);
    }
};

}  // namespace

bool IsNotice(int code) {
    return (code >= 2100 && code < 2200) || code == 10090 || code == 10167;
}

types::Error ToError(const ErrorMessage& error) {
    ErrorCategory category = ErrorCategory::kRejected;
    const std::string text = Lower(error.message);
    switch (error.code) {
        case 200:  // no security definition found
            category = ErrorCategory::kNotFound;
            break;
        case 162:  // historical data service error (pacing among them)
            category = text.find("pacing") != std::string::npos
                           ? ErrorCategory::kRateLimit
                           : ErrorCategory::kRejected;
            break;
        case 420:  // invalid real-time query (pacing)
            category = ErrorCategory::kRateLimit;
            break;
        case 354:    // not subscribed to the market data
        case 10089:  // requested market data requires additional subscription
        case 10090:
        case 10168:  // not subscribed, and delayed data is not enabled
        case 10197:  // no market data during competing live session
            category = ErrorCategory::kAuth;
            break;
        case 502:   // could not connect
        case 504:   // not connected
        case 1100:  // connectivity between IBKR and the gateway lost
            category = ErrorCategory::kNetwork;
            break;
        case 366:  // no historical data query found (already finished)
        case 322:  // error processing request
            category = ErrorCategory::kServer;
            break;
        default:
            break;
    }
    return types::Error{category,
                        "IBKR error " + std::to_string(error.code) + ": " +
                            error.message,
                        std::nullopt, std::to_string(error.code),
                        category == ErrorCategory::kRateLimit
                            ? std::optional(std::chrono::milliseconds(15'000))
                            : std::nullopt};
}

Session::Session(int fd) : mFd(fd) {}

Session::~Session() { Close(); }

Result<std::unique_ptr<Session>> Session::Connect(const Options& options) {
    const auto deadline = Clock::now() + options.connect_timeout;
    auto fd = ConnectSocket(options.host, options.port, deadline);
    if (!fd) {
        return std::unexpected(fd.error());
    }
    std::unique_ptr<Session> session(new Session(*fd));
    if (auto ok = SendAll(*fd, HandshakeRequest()); !ok) {
        return std::unexpected(ok.error());
    }
    auto body = ReadFrame(*fd, session->mFrames, deadline);
    if (!body) {
        return std::unexpected(body.error());
    }
    auto reply = ParseHandshakeReply(*body);
    if (!reply) {
        return std::unexpected(reply.error());
    }
    if (reply->server_version < kMinServerVersion) {
        return MakeError(ErrorCategory::kUnsupported,
                         "IBKR: the gateway speaks API version " +
                             std::to_string(reply->server_version) +
                             ", older than " +
                             std::to_string(kMinServerVersion) +
                             "; update TWS or IB Gateway to 10.50.1 or later");
    }
    session->mServerVersion = reply->server_version;
    if (auto ok = SendAll(
            *fd, FrameProtobuf(out::kStartApi, EncodeStartApi(options.client_id)));
        !ok) {
        return std::unexpected(ok.error());
    }

    // The gateway is ready once it has sent the next order id and the
    // account list; errors before then are only logged (a duplicate client
    // id, for one, comes as error 326 and then a closed socket).
    bool have_order_id = false;
    bool have_accounts = false;
    while (!have_order_id || !have_accounts) {
        auto frame = ReadFrame(*fd, session->mFrames, deadline);
        if (!frame) {
            return std::unexpected(frame.error());
        }
        auto message = SplitMessage(*frame);
        if (!message) {
            return std::unexpected(message.error());
        }
        if (!message->protobuf) {
            continue;
        }
        switch (message->id) {
            case in::kNextValidId: {
                auto id = DecodeNextValidId(message->payload);
                if (!id) {
                    return std::unexpected(id.error());
                }
                session->mFirstOrderId = *id;
                have_order_id = true;
                break;
            }
            case in::kManagedAccounts: {
                auto accounts = DecodeManagedAccounts(message->payload);
                if (!accounts) {
                    return std::unexpected(accounts.error());
                }
                session->mAccounts = std::move(*accounts);
                have_accounts = true;
                break;
            }
            case in::kErrorMessage: {
                auto error = DecodeErrorMessage(message->payload);
                if (error && !IsNotice(error->code)) {
                    if (error->code == 326) {  // client id in use
                        return MakeError(
                            ErrorCategory::kRejected,
                            "IBKR: client id " +
                                std::to_string(options.client_id) +
                                " is already connected to the gateway");
                    }
                    spdlog::warn("ibkr: {}", ToError(*error).message);
                }
                break;
            }
            default:
                break;
        }
    }
    session->mConnected = true;
    session->mReader = std::thread([raw = session.get()] { raw->ReadLoop(); });
    return session;
}

void Session::Close() {
    std::call_once(mCloseOnce, [this] {
        if (mFd >= 0) {
            ::shutdown(mFd, SHUT_RDWR);
        }
        if (mReader.joinable()) {
            mReader.join();
        } else {
            Disconnected(NetworkError("IBKR: connection closed"));
        }
        if (mFd >= 0) {
            ::close(mFd);
            mFd = -1;
        }
    });
}

void Session::Register(std::int32_t req_id, Handlers handlers) {
    std::lock_guard lock(mHandlersMutex);
    mHandlers[req_id] = std::make_shared<Handlers>(std::move(handlers));
}

void Session::Unregister(std::int32_t req_id) {
    {
        std::lock_guard lock(mHandlersMutex);
        mHandlers.erase(req_id);
    }
    // Wait out a handler the reader thread may be running now, so the
    // caller can free what the handler uses once this returns.
    std::lock_guard dispatch(mDispatchMutex);
}

Result<void> Session::Send(int message_id, std::string_view body) {
    if (!mConnected) {
        return std::unexpected(NetworkError("IBKR: not connected"));
    }
    std::lock_guard lock(mSendMutex);
    return SendAll(mFd, FrameProtobuf(message_id, body));
}

void Session::ReadLoop() {
    mReaderId = std::this_thread::get_id();
    std::array<char, 65536> buffer{};
    std::string reason = "IBKR: the gateway closed the connection";
    while (true) {
        bool failed = false;
        while (true) {
            auto body = mFrames.Next();
            if (!body) {
                reason = body.error().message;
                failed = true;
                break;
            }
            if (!*body) {
                break;
            }
            auto message = SplitMessage(**body);
            if (!message) {
                spdlog::warn("ibkr: {}", message.error().message);
                continue;
            }
            Dispatch(*message);
        }
        if (failed) {
            break;
        }
        const auto n = ::recv(mFd, buffer.data(), buffer.size(), 0);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            reason = std::string("IBKR: recv failed: ") + std::strerror(errno);
            break;
        }
        mFrames.Append(std::string_view(buffer.data(), static_cast<std::size_t>(n)));
    }
    Disconnected(NetworkError(reason));
}

void Session::Dispatch(const Message& message) {
    if (!message.protobuf) {
        return;  // tickEFP, never requested
    }
    if (message.id == in::kCurrentTime) {
        {
            std::lock_guard lock(mPingMutex);
            ++mPingAnswers;
        }
        mPingCv.notify_all();
        return;
    }
    std::lock_guard dispatch(mDispatchMutex);
    if (message.id == in::kErrorMessage) {
        auto error = DecodeErrorMessage(message.payload);
        if (!error) {
            spdlog::warn("ibkr: {}", error.error().message);
            return;
        }
        std::shared_ptr<Handlers> handlers;
        if (error->id >= 0) {
            std::lock_guard lock(mHandlersMutex);
            if (auto it = mHandlers.find(error->id); it != mHandlers.end()) {
                handlers = it->second;
            }
        }
        if (IsNotice(error->code)) {
            if (error->id >= 0) {
                spdlog::info("ibkr: notice {} (request {}): {}", error->code,
                             error->id, error->message);
            } else {
                spdlog::info("ibkr: notice {}: {}", error->code,
                             error->message);
            }
            if (handlers && handlers->on_notice) {
                handlers->on_notice(*error);
            }
            return;
        }
        if (handlers && handlers->on_error) {
            handlers->on_error(*error);
            return;
        }
        if (!handlers && error->id >= 0 && error->code == 300) {
            // "Can't find EId": the answer to cancelling a request the
            // gateway had already ended (with an error of its own).
            spdlog::debug("ibkr: {}", ToError(*error).message);
            return;
        }
        // Connection-level: 1100 lost, 1101/1102 restored (data lost or
        // kept), and errors for requests no longer registered.
        spdlog::warn("ibkr: {}", ToError(*error).message);
        if (error->id < 0 && error->code == 1101) {
            // The gateway is back in touch with IBKR but dropped every
            // subscription: end them all, so streams subscribe again.
            EndRequests(NetworkError(
                "IBKR: the gateway's connection to IBKR was restored with "
                "its market data subscriptions lost (error 1101)"));
        } else if (error->id < 0 &&
                   (error->code == 1100 || error->code == 1102)) {
            std::vector<std::shared_ptr<Handlers>> all;
            {
                std::lock_guard lock(mHandlersMutex);
                for (const auto& [id, h] : mHandlers) {
                    all.push_back(h);
                }
            }
            for (const auto& h : all) {
                if (h->on_connection) {
                    h->on_connection(*error);
                }
            }
        }
        return;
    }
    switch (message.id) {
        case in::kTickPrice:
        case in::kTickSize:
        case in::kTickString:
        case in::kContractData:
        case in::kContractDataEnd:
        case in::kHistoricalData:
        case in::kHistoricalDataUpdate:
        case in::kHistoricalDataEnd:
        case in::kMarketDataType:
        case in::kTickReqParams:
            break;
        default:
            return;  // not addressed to a request Kestrel makes
    }
    auto req_id = DecodeReqIdOnly(message.payload);
    if (!req_id) {
        spdlog::warn("ibkr: {}", req_id.error().message);
        return;
    }
    std::shared_ptr<Handlers> handlers;
    {
        std::lock_guard lock(mHandlersMutex);
        if (auto it = mHandlers.find(*req_id); it != mHandlers.end()) {
            handlers = it->second;
        }
    }
    if (handlers && handlers->on_message) {
        handlers->on_message(message);
    }
}

void Session::Disconnected(const types::Error& error) {
    mConnected = false;
    {
        std::lock_guard lock(mPingMutex);  // wake a Ping waiting in vain
    }
    mPingCv.notify_all();
    std::lock_guard dispatch(mDispatchMutex);
    EndRequests(error);
}

void Session::EndRequests(const types::Error& error) {
    std::unordered_map<std::int32_t, std::shared_ptr<Handlers>> handlers;
    {
        std::lock_guard lock(mHandlersMutex);
        handlers.swap(mHandlers);
    }
    for (auto& [id, h] : handlers) {
        if (h->on_disconnect) {
            h->on_disconnect(error);
        }
    }
}

Result<std::vector<ContractData>> Session::RequestContractDetails(
    const Contract& contract, std::chrono::milliseconds timeout) {
    if (auto ok = RefuseOnReader("a contract details request"); !ok) {
        return std::unexpected(ok.error());
    }
    auto pending = std::make_shared<Pending<std::vector<ContractData>>>();
    const auto req_id = NextRequestId();
    Register(req_id,
             Handlers{
                 .on_message =
                     [pending](const Message& m) {
                         if (m.id == in::kContractDataEnd) {
                             pending->Finish();
                             return;
                         }
                         if (m.id != in::kContractData) {
                             return;
                         }
                         auto data = DecodeContractData(m.payload);
                         if (!data) {
                             pending->Finish(data.error());
                             return;
                         }
                         std::lock_guard lock(pending->mutex);
                         pending->value.push_back(std::move(*data));
                     },
                 .on_error =
                     [pending](const ErrorMessage& e) {
                         pending->Finish(ToError(e));
                     },
                 .on_disconnect =
                     [pending](const types::Error& e) { pending->Finish(e); },
             });
    if (auto ok = Send(out::kRequestContractData,
                       EncodeContractDataRequest(req_id, contract));
        !ok) {
        Unregister(req_id);
        return std::unexpected(ok.error());
    }
    auto result = pending->Wait(timeout, "contract details");
    Unregister(req_id);
    if (result && result->empty()) {
        return MakeError(ErrorCategory::kNotFound,
                         "IBKR: no contract matches " + contract.symbol + " " +
                             contract.sec_type + " on " + contract.exchange);
    }
    return result;
}

Result<std::vector<HistoricalBar>> Session::RequestHistoricalData(
    HistoricalDataRequest request, std::chrono::milliseconds timeout,
    bool* delayed) {
    if (auto ok = RefuseOnReader("a historical data request"); !ok) {
        return std::unexpected(ok.error());
    }
    auto pending = std::make_shared<Pending<std::vector<HistoricalBar>>>();
    auto late = std::make_shared<std::atomic<bool>>(false);
    request.req_id = NextRequestId();
    request.keep_up_to_date = false;
    Register(request.req_id,
             Handlers{
                 .on_message =
                     [pending](const Message& m) {
                         if (m.id == in::kHistoricalDataEnd) {
                             pending->Finish();
                             return;
                         }
                         if (m.id != in::kHistoricalData) {
                             return;
                         }
                         auto data = DecodeHistoricalData(m.payload);
                         if (!data) {
                             pending->Finish(data.error());
                             return;
                         }
                         std::lock_guard lock(pending->mutex);
                         for (auto& bar : data->bars) {
                             pending->value.push_back(std::move(bar));
                         }
                     },
                 .on_error =
                     [pending](const ErrorMessage& e) {
                         // "HMDS query returned no data" is an empty answer.
                         if (e.code == 162 && Lower(e.message).find(
                                                  "returned no data") !=
                                                  std::string::npos) {
                             pending->Finish();
                             return;
                         }
                         pending->Finish(ToError(e));
                     },
                 .on_disconnect =
                     [pending](const types::Error& e) { pending->Finish(e); },
                 .on_notice =
                     [late](const ErrorMessage& e) {
                         if (e.code == 2188) {
                             late->store(true);
                         }
                     },
             });
    if (auto ok = Send(out::kRequestHistoricalData,
                       EncodeHistoricalDataRequest(request));
        !ok) {
        Unregister(request.req_id);
        return std::unexpected(ok.error());
    }
    auto result = pending->Wait(timeout, "historical data");
    Unregister(request.req_id);
    if (delayed != nullptr) {
        *delayed = late->load();  // its notice came before the data's end
    }
    if (!result && result.error().category == ErrorCategory::kTimeout) {
        // Stop the gateway sending a late answer to a request nobody awaits.
        if (auto ok = Send(out::kCancelHistoricalData,
                           EncodeCancelHistoricalData(request.req_id));
            !ok) {
            spdlog::debug("ibkr: cancelling a timed-out request: {}",
                          ok.error().message);
        }
    }
    return result;
}

types::Result<void> Session::RefuseOnReader(std::string_view what) const {
    if (std::this_thread::get_id() == mReaderId.load()) {
        return MakeError(ErrorCategory::kInternal,
                         "IBKR: " + std::string(what) +
                             " made on the connection's reader thread (from "
                             "a reply handler), where it could never be "
                             "answered");
    }
    return {};
}

types::Result<void> Session::Ping(std::chrono::milliseconds timeout) {
    if (auto ok = RefuseOnReader("a ping"); !ok) {
        return ok;
    }
    std::uint64_t before = 0;
    {
        std::lock_guard lock(mPingMutex);
        before = mPingAnswers;
    }
    if (auto ok = Send(out::kRequestCurrentTime, EncodeCurrentTimeRequest());
        !ok) {
        return ok;
    }
    std::unique_lock lock(mPingMutex);
    if (!mPingCv.wait_for(lock, timeout, [&] {
            return mPingAnswers > before || !mConnected.load();
        })) {
        return MakeError(ErrorCategory::kTimeout,
                         "IBKR: the gateway did not answer a ping in time");
    }
    if (mPingAnswers == before) {
        return MakeError(ErrorCategory::kNetwork, "IBKR: connection closed");
    }
    return {};
}

}  // namespace kestrel::data::ibkr
