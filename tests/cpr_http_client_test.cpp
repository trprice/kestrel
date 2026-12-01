#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kestrel/net/http_client.hpp"
#include "kestrel/net/timed_http_client.hpp"
#include "test_helpers.hpp"

namespace kestrel::net {
namespace {

// A keep-alive HTTP/1.1 server on the loopback interface. It counts the
// connections it accepts and records each request's method, target and body,
// and answers every request with 200 "ok".
class LoopbackServer {
   public:
    struct Seen {
        std::string method;
        std::string target;
        std::string body;
    };

    LoopbackServer() {
        mListen = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        ::bind(mListen, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
        ::listen(mListen, 8);
        socklen_t len = sizeof addr;
        ::getsockname(mListen, reinterpret_cast<sockaddr*>(&addr), &len);
        mPort = ntohs(addr.sin_port);
        mAccepter = std::thread([this] { AcceptLoop(); });
    }

    ~LoopbackServer() {
        ::shutdown(mListen, SHUT_RDWR);
        ::close(mListen);
        mAccepter.join();
        std::vector<int> fds;
        std::vector<std::thread> servers;
        {
            std::lock_guard lock(mMutex);
            mStopping = true;
            fds = mConnections;
            servers = std::move(mServers);
        }
        mCv.notify_all();
        for (int fd : fds) {
            ::shutdown(fd, SHUT_RDWR);
        }
        for (auto& t : servers) {
            t.join();
        }
        for (int fd : fds) {
            ::close(fd);
        }
    }

    std::string Url(const std::string& path) const {
        return "http://127.0.0.1:" + std::to_string(mPort) + path;
    }
    void RedirectTo(std::string location) {
        std::lock_guard lock(mMutex);
        mRedirect = std::move(location);
    }
    void SetDelay(std::chrono::milliseconds delay) {
        std::lock_guard lock(mMutex);
        mDelay = delay;
    }
    int Accepted() const { return mAccepted; }
    std::vector<Seen> Requests() {
        std::lock_guard lock(mMutex);
        return mSeen;
    }

   private:
    void AcceptLoop() {
        for (;;) {
            const int fd = ::accept(mListen, nullptr, nullptr);
            if (fd < 0) {
                return;  // shut down
            }
            ++mAccepted;
            std::lock_guard lock(mMutex);
            mConnections.push_back(fd);
            mServers.emplace_back([this, fd] { Serve(fd); });
        }
    }

    void Serve(int fd) {
        std::string buffer;
        char chunk[4096];
        for (;;) {
            std::size_t end;
            while ((end = buffer.find("\r\n\r\n")) == std::string::npos) {
                const ssize_t n = ::recv(fd, chunk, sizeof chunk, 0);
                if (n <= 0) {
                    return;
                }
                buffer.append(chunk, static_cast<std::size_t>(n));
            }
            const std::string head = buffer.substr(0, end);
            buffer.erase(0, end + 4);
            std::size_t length = 0;
            if (auto at = head.find("Content-Length: "); at != std::string::npos) {
                length = std::strtoul(head.c_str() + at + 16, nullptr, 10);
            }
            while (buffer.size() < length) {
                const ssize_t n = ::recv(fd, chunk, sizeof chunk, 0);
                if (n <= 0) {
                    return;
                }
                buffer.append(chunk, static_cast<std::size_t>(n));
            }
            Seen seen;
            const auto space = head.find(' ');
            seen.method = head.substr(0, space);
            seen.target = head.substr(space + 1, head.find(' ', space + 1) - space - 1);
            seen.body = buffer.substr(0, length);
            buffer.erase(0, length);
            std::string redirect;
            {
                std::unique_lock lock(mMutex);
                mSeen.push_back(std::move(seen));
                redirect = mRedirect;
                if (mDelay.count() > 0 && !mStopping) {
                    const auto d = mDelay;
                    mCv.wait_for(lock, d, [this] { return mStopping; });
                    if (mStopping) {
                        return;
                    }
                }
            }
            const std::string reply =
                redirect.empty()
                    ? "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"
                    : "HTTP/1.1 302 Found\r\nLocation: " + redirect +
                          "\r\nContent-Length: 0\r\n\r\n";
            ::send(fd, reply.data(), reply.size(), MSG_NOSIGNAL);
        }
    }

    int mListen = -1;
    int mPort = 0;
    std::atomic<int> mAccepted{0};
    std::thread mAccepter;
    std::mutex mMutex;  // guards the members below
    std::condition_variable mCv;
    bool mStopping = false;
    std::chrono::milliseconds mDelay{0};
    std::vector<int> mConnections;
    std::vector<std::thread> mServers;
    std::vector<Seen> mSeen;
    std::string mRedirect;
};

HttpRequest Get(const std::string& url) {
    HttpRequest r;
    r.url = url;
    return r;
}

TEST(CprHttpClient, ReusesTheConnectionForLaterRequests) {
    LoopbackServer server;
    CprHttpClient client;
    for (int i = 0; i < 5; ++i) {
        auto r = client.Send(Get(server.Url("/api/v3/time")));
        ASSERT_OK(r);
        EXPECT_EQ(r->body, "ok");
    }
    EXPECT_EQ(server.Accepted(), 1);
    EXPECT_EQ(server.Requests().size(), 5u);
}

TEST(CprHttpClient, AReusedSessionCarriesNothingFromTheLastRequest) {
    LoopbackServer server;
    CprHttpClient client;

    HttpRequest post;
    post.method = HttpMethod::kPost;
    post.url = server.Url("/api/v3/order");
    post.raw_query = "symbol=ZECUSDT&signature=abc";
    post.body = "payload";
    ASSERT_OK(client.Send(post));

    HttpRequest get = Get(server.Url("/api/v3/openOrders"));
    get.query = {{"symbol", "ZECUSDT"}};
    ASSERT_OK(client.Send(get));

    HttpRequest del;
    del.method = HttpMethod::kDelete;
    del.url = server.Url("/api/v3/order");
    del.raw_query = "orderId=7";
    ASSERT_OK(client.Send(del));

    const auto seen = server.Requests();
    ASSERT_EQ(seen.size(), 3u);
    EXPECT_EQ(seen[0].method, "POST");
    EXPECT_EQ(seen[0].target, "/api/v3/order?symbol=ZECUSDT&signature=abc");
    EXPECT_EQ(seen[0].body, "payload");
    EXPECT_EQ(seen[1].method, "GET");
    EXPECT_EQ(seen[1].target, "/api/v3/openOrders?symbol=ZECUSDT");
    EXPECT_EQ(seen[1].body, "");  // the POST's body is not sent again
    EXPECT_EQ(seen[2].method, "DELETE");
    EXPECT_EQ(seen[2].target, "/api/v3/order?orderId=7");  // no old query
    EXPECT_EQ(seen[2].body, "");
    EXPECT_EQ(server.Accepted(), 1);
}

TEST(CprHttpClient, ConcurrentRequestsEachGetTheirOwnSession) {
    LoopbackServer server;
    CprHttpClient client;
    std::atomic<int> ok{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 3; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 20; ++i) {
                if (client.Send(Get(server.Url("/x")))) {
                    ++ok;
                }
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    EXPECT_EQ(ok.load(), 60);
    // At most one connection per thread at a time, reused after that.
    EXPECT_LE(server.Accepted(), 3);
}

TEST(CprHttpClient, ATransportFailureIsReportedAndNotReused) {
    CprHttpClient client(std::chrono::milliseconds(500));
    // Nothing listens on port 1.
    auto r = client.Send(Get("http://127.0.0.1:1/x"));
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().category, types::ErrorCategory::kNetwork);

    // The client still works afterwards, on a fresh connection.
    LoopbackServer server;
    ASSERT_OK(client.Send(Get(server.Url("/x"))));
    EXPECT_EQ(server.Accepted(), 1);
}

TEST(CprHttpClient, RefusesRedirectsRatherThanForwardingSignedHeaders) {
    LoopbackServer origin;
    LoopbackServer target;
    origin.RedirectTo(target.Url("/stolen"));

    CprHttpClient client;
    HttpRequest post;
    post.method = HttpMethod::kPost;
    post.url = origin.Url("/0/private/AddOrder");
    post.headers["API-Key"] = "secret-key";
    post.headers["API-Sign"] = "secret-sign";
    post.body = "nonce=1";

    auto r = client.Send(post);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().http_status, 302);
    EXPECT_EQ(target.Accepted(), 0);
    EXPECT_TRUE(target.Requests().empty());
}

TEST(CprHttpClient, PerRequestTimeoutOverridesDefaultWithoutLeakingOnReuse) {
    LoopbackServer server;
    CprHttpClient client(std::chrono::milliseconds(80));

    // A longer per-request timeout overrides the 80 ms client default.
    server.SetDelay(std::chrono::milliseconds(160));
    HttpRequest extended = Get(server.Url("/slow"));
    extended.timeout = std::chrono::milliseconds(500);
    ASSERT_OK(client.Send(extended));
    EXPECT_EQ(server.Accepted(), 1);

    // Reusing that idle session with no per-request timeout restores the 80 ms
    // client default rather than keeping the 500 ms override.
    auto timed_out = client.Send(Get(server.Url("/default")));
    ASSERT_FALSE(timed_out);
    EXPECT_EQ(timed_out.error().category, types::ErrorCategory::kTimeout);
    EXPECT_EQ(server.Accepted(), 1);

    // A shorter per-request timeout also overrides a generous client default.
    CprHttpClient generous(std::chrono::milliseconds(2000));
    HttpRequest tight = Get(server.Url("/tight"));
    tight.timeout = std::chrono::milliseconds(40);
    auto short_fail = generous.Send(tight);
    ASSERT_FALSE(short_fail);
    EXPECT_EQ(short_fail.error().category, types::ErrorCategory::kTimeout);
}

TEST(CprHttpClient, MakeTimedHttpClientSharesOneConnectionPoolAcrossWrappers) {
    LoopbackServer server;
    HttpLatency().Summarize(true);

    auto a = MakeTimedHttpClient(std::chrono::milliseconds(500));
    auto b = MakeTimedHttpClient(std::chrono::milliseconds(5000),
                                 std::chrono::milliseconds(3000));

    ASSERT_OK(a->Send(Get(server.Url("/one"))));
    ASSERT_OK(b->Send(Get(server.Url("/two"))));
    EXPECT_EQ(server.Accepted(), 1);
    EXPECT_EQ(server.Requests().size(), 2u);
    EXPECT_EQ(HttpLatency().Summarize(true).size(), 2u);
}

TEST(CprHttpClient, SharedHttpClientReleasesPoolWhenLastOwnerDrops) {
    LoopbackServer server;
    std::weak_ptr<HttpClient> first_pool;
    {
        auto raw = SharedHttpClient();
        ASSERT_NE(raw, nullptr);
        first_pool = raw;

        auto timed_a = MakeTimedHttpClient(std::chrono::milliseconds(500));
        auto timed_b = MakeTimedHttpClient(std::chrono::milliseconds(1000));
        EXPECT_EQ(SharedHttpClient().get(), raw.get());

        ASSERT_OK(timed_a->Send(Get(server.Url("/first"))));
        ASSERT_OK(timed_b->Send(Get(server.Url("/second"))));
        EXPECT_EQ(server.Accepted(), 1);

        raw.reset();
        timed_a.reset();
        EXPECT_FALSE(first_pool.expired());
        timed_b.reset();
    }
    // Once all live owners drop their shared_ptr, the pool destroys before
    // static teardown rather than lingering until process exit.
    EXPECT_TRUE(first_pool.expired());

    auto recreated = SharedHttpClient();
    ASSERT_NE(recreated, nullptr);
    ASSERT_OK(recreated->Send(Get(server.Url("/recreated"))));
    EXPECT_EQ(server.Accepted(), 2);
}

}  // namespace
}  // namespace kestrel::net
