#include "kestrel/data/binanceus_ws_host.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "binanceus_ws_test_support.hpp"
#include "kestrel/util/json.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using namespace std::chrono_literals;
using kestrel::testing::BinanceUSWire;
using kestrel::testing::D;
using kestrel::testing::FakeBinanceUSSocket;

TEST(BinanceUSWsHostTest, BuildsCombinedUrlsWithoutTrailingSlashDuplication) {
    EXPECT_EQ(data::BuildBinanceUSCombinedUrl(
                  "wss://stream.binance.us:9443/",
                  {"btcusd@bookTicker", "btcusd@trade"}),
              "wss://stream.binance.us:9443/stream?streams="
              "btcusd@bookTicker/btcusd@trade");
}

TEST(BinanceUSWsHostTest, RoutesCombinedStreamsFallbackAndCountsReconnects) {
    auto wire = std::make_shared<BinanceUSWire>();
    std::vector<bool> opens;
    std::vector<std::string> closes;
    std::vector<types::Decimal> book_bids;
    std::vector<std::string> fallback_streams;
    const types::Timestamp t0 = types::FromEpochMillis(1'700'000'000'123);

    data::BinanceUSWsHost::Callbacks cb;
    cb.on_open = [&](bool reconnected) { opens.push_back(reconnected); };
    cb.on_close = [&](std::string_view reason) {
        closes.emplace_back(reason);
    };
    cb.streams["btcusd@bookTicker"] = [&](std::string_view stream,
                                          const nlohmann::json& payload,
                                          types::Timestamp received) {
        EXPECT_EQ(stream, "btcusd@bookTicker");
        EXPECT_EQ(received, t0);
        auto bid = util::JsonDecimal(payload.at("b"));
        ASSERT_OK(bid);
        book_bids.push_back(*bid);
    };
    cb.on_stream = [&](std::string_view stream, const nlohmann::json&,
                       types::Timestamp) {
        fallback_streams.emplace_back(stream);
    };

    data::BinanceUSWsHost host(
        "wss://stream.binance.us:9443/stream?streams=btcusd@bookTicker",
        std::move(cb),
        data::BinanceUSWsHost::Options{0ms, [t0] { return t0; }},
        std::make_unique<FakeBinanceUSSocket>(wire));
    EXPECT_EQ(host.ReconnectCount(), 0u);

    host.Start();
    EXPECT_EQ(wire->started, 1);

    wire->Fire(BinanceUSWire::Event::kOpen);
    EXPECT_EQ(opens, std::vector<bool>{false});
    EXPECT_EQ(host.ReconnectCount(), 0u);

    wire->Fire(BinanceUSWire::Event::kMessage,
               R"({"stream":"btcusd@bookTicker","data":{"b":100.12345678}})");
    ASSERT_EQ(book_bids.size(), 1u);
    EXPECT_EQ(book_bids[0], D("100.12345678"));

    wire->Fire(BinanceUSWire::Event::kMessage,
               R"({"stream":"ethusd@trade","data":{"p":"2000.50"}})");
    EXPECT_EQ(fallback_streams, std::vector<std::string>{"ethusd@trade"});

    wire->Fire(BinanceUSWire::Event::kClose, "1006 dropped");
    EXPECT_EQ(closes, std::vector<std::string>{"1006 dropped"});

    wire->Fire(BinanceUSWire::Event::kOpen);
    EXPECT_EQ(opens, (std::vector<bool>{false, true}));
    EXPECT_EQ(host.ReconnectCount(), 1u);

    wire->Fire(BinanceUSWire::Event::kClose, "1001 rollover");
    wire->Fire(BinanceUSWire::Event::kOpen);
    EXPECT_EQ(opens, (std::vector<bool>{false, true, true}));
    EXPECT_EQ(host.ReconnectCount(), 2u);

    host.Stop();
    EXPECT_EQ(wire->stopped, 1);
}

TEST(BinanceUSWsHostTest,
     RawMessagesSendFarewellSwallowThrowsAndRejectUnparseableFrames) {
    auto wire = std::make_shared<BinanceUSWire>();
    int messages = 0;
    int parse_errors = 0;

    data::BinanceUSWsHost::Callbacks cb;
    cb.on_message = [&](const nlohmann::json& msg, types::Timestamp) {
        ++messages;
        if (msg.contains("throw_std")) {
            throw std::runtime_error("boom");
        }
        if (msg.contains("throw_int")) {
            throw 7;
        }
    };
    cb.on_parse_error = [&](std::string_view reason) {
        EXPECT_FALSE(reason.empty());
        ++parse_errors;
    };
    cb.on_stop = [] { return std::string(R"({"method":"bye"})"); };

    data::BinanceUSWsHost host("wss://ws-api.binance.us:443/ws-api/v3",
                               std::move(cb),
                               data::BinanceUSWsHost::Options{0ms, types::Now},
                               std::make_unique<FakeBinanceUSSocket>(wire));
    EXPECT_FALSE(host.Send(R"({"id":1})"));

    host.Start();
    EXPECT_FALSE(host.Send(R"({"id":1})"));

    wire->Fire(BinanceUSWire::Event::kOpen);
    EXPECT_TRUE(host.Send(R"({"id":1})"));
    ASSERT_EQ(wire->sent.size(), 1u);
    EXPECT_EQ(wire->sent[0]["id"], 1);

    // Malformed JSON and throwing callbacks never escape OnEvent.
    EXPECT_NO_THROW(wire->Fire(BinanceUSWire::Event::kMessage, "{not json"));
    EXPECT_EQ(messages, 0);
    EXPECT_EQ(parse_errors, 1);
    EXPECT_NO_THROW(
        wire->Fire(BinanceUSWire::Event::kMessage, R"({"throw_std":true})"));
    EXPECT_NO_THROW(
        wire->Fire(BinanceUSWire::Event::kMessage, R"({"throw_int":true})"));
    EXPECT_EQ(messages, 2);

    host.Reconnect();
    EXPECT_EQ(wire->closes, 1);
    EXPECT_FALSE(host.Send(R"({"id":2})"));

    wire->Fire(BinanceUSWire::Event::kOpen);
    host.Stop();
    ASSERT_EQ(wire->sent.size(), 2u);
    EXPECT_EQ(wire->sent[1]["method"], "bye");
    EXPECT_EQ(wire->stopped, 1);

    // Second Stop() is idempotent and sends no duplicate farewell.
    host.Stop();
    EXPECT_EQ(wire->sent.size(), 2u);
    EXPECT_EQ(wire->stopped, 1);
}

TEST(BinanceUSWsHostTest,
     SilenceWatchdogClosesSilentSocketWhilePingPongHeartbeatsKeepItAlive) {
    auto wire = std::make_shared<BinanceUSWire>();
    data::BinanceUSWsHost host(
        "wss://ws-api.binance.us:443/ws-api/v3", {},
        data::BinanceUSWsHost::Options{250ms, types::Now},
        std::make_unique<FakeBinanceUSSocket>(wire));
    host.Start();
    wire->Fire(BinanceUSWire::Event::kOpen);

    // WebSocket ping/pong frames across 400 ms (> 250 ms timeout) keep an idle
    // stream alive without any JSON messages.
    for (int i = 0; i < 8; ++i) {
        std::this_thread::sleep_for(50ms);
        wire->Fire(BinanceUSWire::Event::kHeartbeat);
    }
    {
        std::lock_guard lock(wire->mutex);
        EXPECT_EQ(wire->closes, 0);
    }

    // Complete silence closes the socket so IXWebSocket reconnects.
    EXPECT_TRUE(wire->WaitForCloses(1));

    // Disconnected while awaiting reconnect: watchdog does not close again.
    std::this_thread::sleep_for(320ms);
    {
        std::lock_guard lock(wire->mutex);
        EXPECT_EQ(wire->closes, 1);
    }

    // Reconnect and verify outgoing Send() alone does NOT reset the silence
    // watchdog when nothing comes back from the server.
    wire->Fire(BinanceUSWire::Event::kOpen);
    for (int i = 0; i < 8; ++i) {
        std::this_thread::sleep_for(40ms);
        host.Send(R"({"id":1})");
    }
    EXPECT_TRUE(wire->WaitForCloses(2, 500ms));

    host.Stop();
}

TEST(BinanceUSWsHostTest,
     ReconnectAfterSchedulesNonBlockingCloseResetsOnCloseAndCancelsOnStop) {
    auto wire = std::make_shared<BinanceUSWire>();
    data::BinanceUSWsHost host("wss://ws-api.binance.us:443/ws-api/v3", {},
                               data::BinanceUSWsHost::Options{0ms, types::Now},
                               std::make_unique<FakeBinanceUSSocket>(wire));
    host.Start();
    wire->Fire(BinanceUSWire::Event::kOpen);

    // 1. ReconnectAfter returns immediately without blocking and closes once
    // the delay elapses.
    const auto t0 = std::chrono::steady_clock::now();
    host.ReconnectAfter(80ms);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 40ms);
    {
        std::lock_guard lock(wire->mutex);
        EXPECT_EQ(wire->closes, 0);
    }
    EXPECT_TRUE(wire->WaitForCloses(1));
    EXPECT_GE(std::chrono::steady_clock::now() - t0, 60ms);

    // 2. An external close + reopen cancels any pending ReconnectAfter from the
    // prior session so the fresh connection is not closed early.
    wire->Fire(BinanceUSWire::Event::kOpen);
    host.ReconnectAfter(90ms);
    wire->Fire(BinanceUSWire::Event::kClose, "1006 peer reset");
    wire->Fire(BinanceUSWire::Event::kOpen);
    std::this_thread::sleep_for(140ms);
    {
        std::lock_guard lock(wire->mutex);
        EXPECT_EQ(wire->closes, 1);
    }

    // 3. Stop() cancels a long pending ReconnectAfter immediately.
    host.ReconnectAfter(10s);
    const auto stop_start = std::chrono::steady_clock::now();
    host.Stop();
    EXPECT_LT(std::chrono::steady_clock::now() - stop_start, 500ms);
    EXPECT_EQ(wire->closes, 1);
}

TEST(BinanceUSWsHostTest, CrossThreadStopBlocksUntilInFlightCallbackFinishes) {
    auto wire = std::make_shared<BinanceUSWire>();
    std::mutex sync;
    std::condition_variable cv;
    bool callback_entered = false;
    bool release_callback = false;
    std::atomic<bool> callback_finished{false};
    std::atomic<bool> stop_returned{false};
    std::atomic<int> calls{0};

    data::BinanceUSWsHost::Callbacks cb;
    cb.on_message = [&](const nlohmann::json&, types::Timestamp) {
        ++calls;
        {
            std::unique_lock lock(sync);
            callback_entered = true;
            cv.notify_all();
            cv.wait_for(lock, 5s, [&] { return release_callback; });
        }
        std::this_thread::sleep_for(15ms);
        callback_finished.store(true, std::memory_order_release);
    };

    data::BinanceUSWsHost host("wss://ws-api.binance.us:443/ws-api/v3",
                               std::move(cb),
                               data::BinanceUSWsHost::Options{0ms, types::Now},
                               std::make_unique<FakeBinanceUSSocket>(wire));
    host.Start();
    wire->Fire(BinanceUSWire::Event::kOpen);

    std::thread event_thread([&] {
        wire->Fire(BinanceUSWire::Event::kMessage, R"({"ok":true})");
    });

    {
        std::unique_lock lock(sync);
        ASSERT_TRUE(cv.wait_for(lock, 5s, [&] { return callback_entered; }));
    }

    std::thread stop_thread([&] {
        host.Stop();
        EXPECT_TRUE(callback_finished.load(std::memory_order_acquire));
        stop_returned.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(30ms);
    EXPECT_FALSE(stop_returned.load(std::memory_order_acquire));

    {
        std::lock_guard lock(sync);
        release_callback = true;
    }
    cv.notify_all();

    event_thread.join();
    stop_thread.join();
    EXPECT_TRUE(stop_returned.load(std::memory_order_acquire));
    EXPECT_EQ(wire->stopped, 1);

    wire->Fire(BinanceUSWire::Event::kMessage, R"({"ok":true})");
    EXPECT_EQ(calls.load(), 1);
}

TEST(BinanceUSWsHostTest,
     ReentrantStopAndSelfDestructionInsideCallbackAreSafe) {
    // Case 1: Stop() from the socket's own callback thread, then destroyed on
    // the caller's thread.
    {
        auto wire = std::make_shared<BinanceUSWire>();
        wire->simulate_socket_thread = true;
        int seen = 0;
        std::unique_ptr<data::BinanceUSWsHost> host;

        data::BinanceUSWsHost::Callbacks cb;
        cb.on_message = [&](const nlohmann::json&, types::Timestamp) {
            ++seen;
            host->Stop();
        };
        host = std::make_unique<data::BinanceUSWsHost>(
            "wss://ws-api.binance.us:443/ws-api/v3", std::move(cb),
            data::BinanceUSWsHost::Options{200ms, types::Now},
            std::make_unique<FakeBinanceUSSocket>(wire));
        host->Start();
        wire->Fire(BinanceUSWire::Event::kOpen);
        wire->Fire(BinanceUSWire::Event::kMessage, R"({"seq":1})");
        wire->Fire(BinanceUSWire::Event::kMessage, R"({"seq":2})");

        EXPECT_EQ(seen, 1);
        EXPECT_EQ(wire->stop_reconnecting, 1);
        EXPECT_EQ(wire->closes, 1);

        host.reset();
        EXPECT_EQ(wire->stopped, 1);
    }

    // Case 2: Destroying the host inside its own callback while captured state
    // in the callback lambda is still accessed afterwards.
    {
        auto wire = std::make_shared<BinanceUSWire>();
        auto marker = std::make_shared<int>(42);
        std::unique_ptr<data::BinanceUSWsHost> host;
        int after_reset = 0;

        data::BinanceUSWsHost::Callbacks cb;
        cb.on_message = [&, marker](const nlohmann::json&, types::Timestamp) {
            host.reset();
            after_reset = *marker;
        };
        host = std::make_unique<data::BinanceUSWsHost>(
            "wss://ws-api.binance.us:443/ws-api/v3", std::move(cb),
            data::BinanceUSWsHost::Options{0ms, types::Now},
            std::make_unique<FakeBinanceUSSocket>(wire));
        host->Start();
        wire->Fire(BinanceUSWire::Event::kOpen);
        wire->Fire(BinanceUSWire::Event::kMessage, R"({"seq":1})");

        EXPECT_EQ(after_reset, 42);
        EXPECT_EQ(wire->stopped, 1);
    }

    // Case 3: Re-entrant Stop() inside callback raced by a cross-thread Stop()
    // still blocks the cross-thread caller until the callback exits.
    {
        auto wire = std::make_shared<BinanceUSWire>();
        std::mutex sync;
        std::condition_variable cv;
        bool reentrant_stopped = false;
        bool release_cb = false;
        std::atomic<bool> cb_exited{false};
        std::atomic<bool> cross_stop_returned{false};
        std::unique_ptr<data::BinanceUSWsHost> host;

        data::BinanceUSWsHost::Callbacks cb;
        cb.on_message = [&](const nlohmann::json&, types::Timestamp) {
            host->Stop();
            {
                std::unique_lock lock(sync);
                reentrant_stopped = true;
                cv.notify_all();
                cv.wait_for(lock, 5s, [&] { return release_cb; });
            }
            std::this_thread::sleep_for(15ms);
            cb_exited.store(true, std::memory_order_release);
        };
        host = std::make_unique<data::BinanceUSWsHost>(
            "wss://ws-api.binance.us:443/ws-api/v3", std::move(cb),
            data::BinanceUSWsHost::Options{0ms, types::Now},
            std::make_unique<FakeBinanceUSSocket>(wire));
        host->Start();
        wire->Fire(BinanceUSWire::Event::kOpen);

        std::thread cb_thread([&] {
            wire->Fire(BinanceUSWire::Event::kMessage, R"({"seq":1})");
        });
        {
            std::unique_lock lock(sync);
            ASSERT_TRUE(
                cv.wait_for(lock, 5s, [&] { return reentrant_stopped; }));
        }

        std::thread cross_thread([&] {
            host->Stop();
            EXPECT_TRUE(cb_exited.load(std::memory_order_acquire));
            cross_stop_returned.store(true, std::memory_order_release);
        });
        std::this_thread::sleep_for(25ms);
        EXPECT_FALSE(cross_stop_returned.load(std::memory_order_acquire));

        {
            std::lock_guard lock(sync);
            release_cb = true;
        }
        cv.notify_all();

        cb_thread.join();
        cross_thread.join();
        EXPECT_TRUE(cross_stop_returned.load(std::memory_order_acquire));
        EXPECT_EQ(wire->stopped, 1);
    }
}

}  // namespace
