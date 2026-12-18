#pragma once

// A stand-in for TWS / IB Gateway on a loopback port: it accepts connections
// one after another, answers the handshake and the API start like the real
// gateway (server version, first order id, account list), and passes every
// request to the test's handler, which answers with Reply().

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <string>
#include <thread>
#include <vector>

#include "kestrel/data/ibkr_protocol.hpp"

namespace kestrel::data::ibkr::testing {

class FakeGateway {
   public:
    // A request the client sent: its message id and Protocol Buffers body.
    struct Request {
        int id = 0;
        std::string body;
        int connection = 0;  // 1 for the first connection, 2 for the next...
    };
    using Handler = std::function<void(FakeGateway&, const Request&)>;

    explicit FakeGateway(int server_version = kMaxServerVersion)
        : mServerVersion(server_version),
          mListen(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        if (mListen < 0) {
            throw std::runtime_error("FakeGateway: socket failed");
        }
        int one = 1;
        ::setsockopt(mListen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(mListen, reinterpret_cast<sockaddr*>(&addr),
                   sizeof(addr)) != 0 ||
            ::listen(mListen, 4) != 0) {
            ::close(mListen);
            throw std::runtime_error("FakeGateway: cannot listen");
        }
        socklen_t len = sizeof(addr);
        ::getsockname(mListen, reinterpret_cast<sockaddr*>(&addr), &len);
        mPort = ntohs(addr.sin_port);
        mThread = std::thread([this] { Serve(); });
    }

    ~FakeGateway() {
        mStop = true;
        DropConnection();
        ::shutdown(mListen, SHUT_RDWR);
        ::close(mListen);
        if (mThread.joinable()) {
            mThread.join();
        }
    }

    FakeGateway(const FakeGateway&) = delete;
    FakeGateway& operator=(const FakeGateway&) = delete;

    int Port() const { return mPort; }

    void OnRequest(Handler handler) {
        std::lock_guard lock(mMutex);
        mHandler = std::move(handler);
    }

    // Sends a Protocol Buffers message to the connected client.
    void Reply(int message_id, const std::string& body) {
        std::lock_guard lock(mSendMutex);
        if (mClient >= 0) {
            const auto frame = FrameProtobuf(message_id, body);
            (void)::send(mClient, frame.data(), frame.size(), MSG_NOSIGNAL);
        }
    }

    // Closes the current connection (as a gateway restart does).
    void DropConnection() {
        std::lock_guard lock(mSendMutex);
        if (mClient >= 0) {
            ::shutdown(mClient, SHUT_RDWR);
        }
    }

    std::vector<Request> Requests() const {
        std::lock_guard lock(mMutex);
        return mRequests;
    }

    std::vector<Request> RequestsWithId(int id) const {
        std::vector<Request> out;
        for (auto& r : Requests()) {
            if (r.id == id) {
                out.push_back(r);
            }
        }
        return out;
    }

    int Connections() const { return mConnections.load(); }

    // Waits until `pred()` holds (checked whenever a request arrives, and
    // every 10 ms), up to `timeout`.
    bool WaitFor(const std::function<bool()>& pred,
                 std::chrono::milliseconds timeout =
                     std::chrono::milliseconds(15'000)) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (pred()) {
                return true;
            }
            std::unique_lock lock(mMutex);
            mCv.wait_for(lock, std::chrono::milliseconds(10));
        }
        return pred();
    }

   private:
    static bool ReadExact(int fd, std::string& out, std::size_t n) {
        out.resize(n);
        std::size_t got = 0;
        while (got < n) {
            const auto r = ::recv(fd, out.data() + got, n - got, 0);
            if (r <= 0) {
                return false;
            }
            got += static_cast<std::size_t>(r);
        }
        return true;
    }

    static std::uint32_t BigEndian(const std::string& b) {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            v = (v << 8U) | static_cast<unsigned char>(b[i]);
        }
        return v;
    }

    void SendRaw(const std::string& bytes) {
        std::lock_guard lock(mSendMutex);
        (void)::send(mClient, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    }

    void Serve() {
        while (!mStop) {
            pollfd p{mListen, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0) {
                continue;
            }
            const int fd = ::accept(mListen, nullptr, nullptr);
            if (fd < 0) {
                continue;
            }
            const int connection = ++mConnections;
            {
                std::lock_guard lock(mSendMutex);
                mClient = fd;
            }
            Handle(fd, connection);
            {
                std::lock_guard lock(mSendMutex);
                mClient = -1;
            }
            ::close(fd);
        }
    }

    void Handle(int fd, int connection) {
        std::string head;
        std::string len;
        std::string range;
        if (!ReadExact(fd, head, 4) || head != std::string("API\0", 4) ||
            !ReadExact(fd, len, 4) || !ReadExact(fd, range, BigEndian(len))) {
            return;
        }
        std::string reply = std::to_string(mServerVersion);
        reply.push_back('\0');
        reply += "20261218 09:30:00 EST";
        reply.push_back('\0');
        std::string framed;
        const auto size = static_cast<std::uint32_t>(reply.size());
        for (int shift = 24; shift >= 0; shift -= 8) {
            framed.push_back(static_cast<char>((size >> shift) & 0xFFU));
        }
        SendRaw(framed + reply);
        while (true) {
            std::string length;
            std::string body;
            if (!ReadExact(fd, length, 4) ||
                !ReadExact(fd, body, BigEndian(length))) {
                return;
            }
            auto message = SplitMessage(body);
            if (!message) {
                return;
            }
            Request request{message->id, std::string(message->payload),
                            connection};
            if (request.id == out::kStartApi) {
                Reply(in::kNextValidId, reply::NextValidId(1));
                Reply(in::kManagedAccounts, reply::ManagedAccounts("DU0000000"));
            }
            Handler handler;
            {
                std::lock_guard lock(mMutex);
                handler = mHandler;
            }
            // The handler runs before the request is recorded, so whatever it
            // sets is visible to a test once WaitFor sees the request.
            if (handler) {
                handler(*this, request);
            }
            {
                std::lock_guard lock(mMutex);
                mRequests.push_back(std::move(request));
            }
            mCv.notify_all();
        }
    }

    int mServerVersion;
    int mListen = -1;
    int mPort = 0;
    int mClient = -1;
    std::atomic<bool> mStop{false};
    std::atomic<int> mConnections{0};
    mutable std::mutex mMutex;
    std::mutex mSendMutex;
    std::condition_variable mCv;
    Handler mHandler;
    std::vector<Request> mRequests;
    std::thread mThread;
};

}  // namespace kestrel::data::ibkr::testing
