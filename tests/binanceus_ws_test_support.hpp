#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "kestrel/data/binanceus_ws_host.hpp"

namespace kestrel::testing {

struct BinanceUSWire {
    using Event = data::BinanceUSSocket::Event;

    std::mutex mutex;
    std::condition_variable cv;
    std::string url;
    data::BinanceUSSocket::Handler handler;
    std::vector<std::string> raw_sent;
    std::vector<nlohmann::json> sent;
    std::function<void(const std::string&)> on_send;
    int started = 0;
    int closes = 0;
    int stop_reconnecting = 0;
    int stopped = 0;
    bool simulate_socket_thread = false;
    std::atomic<std::thread::id> active_socket_thread{};

    void Fire(Event event, const std::string& text = "") {
        data::BinanceUSSocket::Handler h;
        bool as_socket_thread = false;
        {
            std::lock_guard lock(mutex);
            h = handler;
            as_socket_thread = simulate_socket_thread;
        }
        if (!h) {
            return;
        }
        if (as_socket_thread) {
            active_socket_thread.store(std::this_thread::get_id(),
                                       std::memory_order_relaxed);
        }
        h(event, text);
        if (as_socket_thread) {
            active_socket_thread.store(std::thread::id{},
                                       std::memory_order_relaxed);
        }
    }

    bool WaitForCloses(
        int target,
        std::chrono::milliseconds timeout = std::chrono::seconds(2)) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, timeout, [&] { return closes >= target; });
    }

    bool WaitForStopped(
        int target,
        std::chrono::milliseconds timeout = std::chrono::seconds(2)) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, timeout, [&] { return stopped >= target; });
    }
};

class FakeBinanceUSSocket final : public data::BinanceUSSocket {
   public:
    explicit FakeBinanceUSSocket(std::shared_ptr<BinanceUSWire> wire)
        : mWire(std::move(wire)) {}

    void Start(const std::string& url, Handler handler) override {
        {
            std::lock_guard lock(mWire->mutex);
            mWire->url = url;
            mWire->handler = std::move(handler);
            ++mWire->started;
        }
        mWire->cv.notify_all();
    }

    void Send(const std::string& text) override {
        std::function<void(const std::string&)> hook;
        {
            std::lock_guard lock(mWire->mutex);
            mWire->raw_sent.push_back(text);
            mWire->sent.push_back(nlohmann::json::parse(text));
            hook = mWire->on_send;
        }
        mWire->cv.notify_all();
        if (hook) {
            hook(text);
        }
    }

    void Close() override {
        {
            std::lock_guard lock(mWire->mutex);
            ++mWire->closes;
        }
        mWire->cv.notify_all();
    }

    void StopReconnecting() override {
        {
            std::lock_guard lock(mWire->mutex);
            ++mWire->stop_reconnecting;
        }
        mWire->cv.notify_all();
    }

    void Stop() override {
        {
            std::lock_guard lock(mWire->mutex);
            ++mWire->stopped;
        }
        mWire->cv.notify_all();
    }

    bool IsOnSocketThread() const override {
        return std::this_thread::get_id() ==
               mWire->active_socket_thread.load(std::memory_order_relaxed);
    }

   private:
    std::shared_ptr<BinanceUSWire> mWire;
};

}  // namespace kestrel::testing
