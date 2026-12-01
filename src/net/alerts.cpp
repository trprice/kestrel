#include "kestrel/net/alerts.hpp"

#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <format>
#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <utility>

namespace kestrel::net {

namespace {

using Clock = std::chrono::steady_clock;

// Set on the worker thread: what it logs itself is not queued again.
thread_local bool tOnAlertWorker = false;

void ReplaceAll(std::string& s, std::string_view from, std::string_view to) {
    if (from.empty()) {
        return;
    }
    for (std::size_t at = s.find(from); at != std::string::npos;
         at = s.find(from, at + to.size())) {
        s.replace(at, from.size(), to);
    }
}

// Two backticks in a row (the start of a ``` that would end the code block)
// get a zero-width space between them. Applying it twice changes nothing.
std::string EscapeLine(std::string line) {
    static constexpr std::string_view kZeroWidthSpace = "\xE2\x80\x8B";
    for (std::size_t at = line.find("``"); at != std::string::npos;
         at = line.find("``", at + 1 + kZeroWidthSpace.size())) {
        line.insert(at + 1, kZeroWidthSpace);
    }
    return line;
}

// Markdown in the bold header (trend_ensemble's underscore) shown as is.
std::string EscapeMarkdown(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '\n' || c == '\r' || c == '\t') {
            out += ' ';  // the header is one line, or the bold breaks
            continue;
        }
        if (std::string_view("\\*_~`|>").find(c) != std::string_view::npos) {
            out += '\\';
        }
        out += c;
    }
    return out;
}

std::string WindowText(std::chrono::milliseconds window) {
    const auto seconds =
        std::chrono::duration_cast<std::chrono::seconds>(window).count();
    if (seconds >= 60 && seconds % 60 == 0) {
        return std::to_string(seconds / 60) + " min";
    }
    return std::to_string(seconds) + " s";
}

bool IsDigit(char c) { return c >= '0' && c <= '9'; }

bool IsWordChar(char c) {
    return IsDigit(c) || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           c == '_';
}

// Whether `text` at `at` starts with `word`, ignoring ASCII case.
bool StartsWithNoCase(std::string_view text, std::size_t at,
                      std::string_view word) {
    if (text.size() - at < word.size()) {
        return false;
    }
    for (std::size_t i = 0; i < word.size(); ++i) {
        const auto lower = [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        };
        if (lower(text[at + i]) != word[i]) {
            return false;
        }
    }
    return true;
}

// The length of the amount at `at` ([-][$][-]digit[digits and commas]
// [.digits]), or 0 if there is none.
std::size_t AmountLength(std::string_view text, std::size_t at) {
    std::size_t i = at;
    for (const char sign : {'-', '$', '-'}) {
        if (i < text.size() && text[i] == sign) {
            ++i;
        }
    }
    if (i >= text.size() || !IsDigit(text[i])) {
        return 0;
    }
    while (i < text.size() && (IsDigit(text[i]) || text[i] == ',')) {
        ++i;
    }
    if (i + 1 < text.size() && text[i] == '.' && IsDigit(text[i + 1])) {
        ++i;
        while (i < text.size() && IsDigit(text[i])) {
            ++i;
        }
    }
    return i - at;
}

// "balance of 12.5" -> "balance of <amount>", and likewise "balance is
// still", "balance is" and "equity", in any case; the wording is kept as
// written. By hand, not std::regex, which recurses per character matched.
std::string MaskAmounts(std::string_view text) {
    static constexpr std::string_view kWords[] = {
        "balance is still ", "balance of ", "balance is ", "equity "};
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        bool masked = false;
        if (i == 0 || !IsWordChar(text[i - 1])) {
            for (const auto word : kWords) {
                if (!StartsWithNoCase(text, i, word)) {
                    continue;
                }
                if (const auto n = AmountLength(text, i + word.size())) {
                    out.append(text.substr(i, word.size()));
                    out += "<amount>";
                    i += word.size() + n;
                    masked = true;
                    break;
                }
            }
        }
        if (!masked) {
            out += text[i];
            ++i;
        }
    }
    return out;
}

}  // namespace

bool IsDiscordWebhookUrl(std::string_view url) {
    // https://(canary.|ptb.)discord.com/api[/vN]/webhooks/<digits>/<token>,
    // matched by hand: this file uses no std::regex (see RedactAlert).
    const auto take = [&url](std::string_view prefix) {
        if (!url.starts_with(prefix)) {
            return false;
        }
        url.remove_prefix(prefix.size());
        return true;
    };
    const auto take_while = [&url](auto pred) {
        std::size_t n = 0;
        while (n < url.size() && pred(url[n])) {
            ++n;
        }
        url.remove_prefix(n);
        return n;
    };
    if (!take("https://")) {
        return false;
    }
    (void)(take("canary.") || take("ptb."));
    if (!take("discord.com/api/")) {
        return false;
    }
    if (take("v") && (take_while(IsDigit) == 0 || !take("/"))) {
        return false;
    }
    if (!take("webhooks/") || take_while(IsDigit) == 0 || !take("/")) {
        return false;
    }
    const auto token = [](char c) { return IsWordChar(c) || c == '-'; };
    return take_while(token) > 0 && url.empty();
}

bool IsHttpsOrLoopbackUrl(std::string_view url, bool require_path) {
    bool https = false;
    if (url.starts_with("https://")) {
        https = true;
        url.remove_prefix(8);
    } else if (url.starts_with("http://")) {
        url.remove_prefix(7);
    } else {
        return false;
    }
    for (const unsigned char c : url) {
        if (c <= 0x20 || c >= 0x7f || c == '@' || c == '?' || c == '#' ||
            c == '\\') {
            return false;
        }
    }
    const auto slash = url.find('/');
    const std::string_view authority =
        slash == std::string_view::npos ? url : url.substr(0, slash);
    const std::string_view path =
        slash == std::string_view::npos ? "" : url.substr(slash);
    if (authority.empty()) {
        return false;
    }
    std::string_view host = authority;
    std::string_view port;
    if (authority.starts_with('[')) {
        const auto close = authority.find(']');
        if (close == std::string_view::npos || close == 1) {
            return false;
        }
        const std::string_view ipv6 = authority.substr(1, close - 1);
        if (ipv6.find(':') == std::string_view::npos ||
            !std::ranges::all_of(ipv6, [](char c) {
                return IsDigit(c) || (c >= 'a' && c <= 'f') ||
                       (c >= 'A' && c <= 'F') || c == ':';
            })) {
            return false;
        }
        host = authority.substr(0, close + 1);
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') {
                return false;
            }
            port = authority.substr(close + 2);
            if (port.empty()) {
                return false;
            }
        }
    } else {
        const auto colon = authority.find(':');
        if (colon != std::string_view::npos) {
            host = authority.substr(0, colon);
            port = authority.substr(colon + 1);
            if (port.empty() || port.find(':') != std::string_view::npos) {
                return false;
            }
        }
        if (host.empty() || host.front() == '.' || host.back() == '.' ||
            host.front() == '-' || host.back() == '-' ||
            host.find("..") != std::string_view::npos ||
            !std::ranges::all_of(host, [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '.' || c == '-';
            })) {
            return false;
        }
    }
    if (!https && host != "127.0.0.1" && host != "localhost" &&
        host != "[::1]") {
        return false;
    }
    if (!port.empty()) {
        if (port.size() > 5 || !std::ranges::all_of(port, IsDigit)) {
            return false;
        }
        int value = 0;
        for (const char c : port) {
            value = value * 10 + (c - '0');
        }
        if (value < 1 || value > 65535) {
            return false;
        }
    }
    if (require_path && path.size() < 2) {
        return false;
    }
    if (path.find("//") != std::string_view::npos) {
        return false;
    }
    return std::ranges::all_of(path, [](char c) {
        return IsWordChar(c) || c == '.' || c == '~' || c == '-' || c == '/';
    });
}

bool IsHeartbeatUrl(std::string_view url) {
    return IsHttpsOrLoopbackUrl(url, true);
}

std::string RedactAlert(std::string_view text,
                        const std::vector<std::string>& secrets) {
    std::string out(text);
    // Longest first, so a secret inside another cannot mask part of it and
    // leave the rest showing.
    std::vector<std::string_view> ordered(secrets.begin(), secrets.end());
    std::ranges::stable_sort(ordered, std::greater{}, &std::string_view::size);
    for (const auto secret : ordered) {
        if (!secret.empty()) {
            ReplaceAll(out, secret, "<secret>");
        }
    }
    // Runs of 32 or more letters and digits, scanned by hand: std::regex
    // recurses per character it matches, and a long line could overflow
    // the worker's stack. (This file uses no std::regex at all; GCC 15
    // also warns, falsely, inside it under -O2 with the sanitizers.)
    std::string masked;
    masked.reserve(out.size());
    for (std::size_t i = 0; i < out.size();) {
        std::size_t end = i;
        // ASCII only, whatever the locale.
        const auto alnum = [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                   (c >= 'a' && c <= 'z');
        };
        while (end < out.size() && alnum(out[end])) {
            ++end;
        }
        if (end - i >= 32) {
            masked += "<redacted>";
        } else {
            masked.append(out, i, end - i);
        }
        if (end == i) {
            masked += out[i];
            ++end;
        }
        i = end;
    }
    // No message holds more than this; the cut comes after the masking
    // above, so it cannot leave part of a secret or token showing.
    constexpr std::size_t kMaxLineBytes = 4096;
    out = std::string(TruncateUtf8(masked, kMaxLineBytes));
    return MaskAmounts(out);
}

std::string AlertDedupKey(std::string_view text) {
    std::string key;
    key.reserve(text.size());
    for (const char c : text) {
        const bool digit = c >= '0' && c <= '9';
        if (!digit) {
            key += c;
        } else if (key.empty() || key.back() != '#') {
            key += '#';
        }
    }
    return key;
}

std::string_view TruncateUtf8(std::string_view text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) {
        return text;
    }
    std::size_t end = max_bytes;
    // Back up to the first byte of the character the cut falls in.
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
        --end;
    }
    return text.substr(0, end);
}

std::string FormatAlertMessage(std::string_view header,
                               const std::vector<std::string>& lines) {
    std::string out = "**" + EscapeMarkdown(header) + "**";
    if (lines.empty()) {
        return out;
    }
    out += "\n```\n";
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) {
            out += '\n';
        }
        out += EscapeLine(lines[i]);
    }
    out += "\n```";
    return out;
}

std::string DiscordWebhookBody(std::string_view content) {
    nlohmann::json body;
    body["content"] = std::string(content);
    body["allowed_mentions"] = {{"parse", nlohmann::json::array()}};
    return body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// --- AlertBatch ------------------------------------------------------------

AlertBatch::AlertBatch(std::chrono::milliseconds dedup_window,
                       std::size_t max_lines, std::size_t max_keys)
    : mWindow(dedup_window),
      mMaxLines(max_lines),
      mMaxKeys(std::max<std::size_t>(max_keys, 1)) {}

void AlertBatch::Push(std::string line) {
    if (mLines.size() >= mMaxLines) {
        ++mDropped;
        return;
    }
    mLines.push_back(std::move(line));
}

void AlertBatch::Summarise(const Seen& seen) {
    if (seen.repeats == 0) {
        return;
    }
    Push(std::format("({} more like this in {}; the last: {})", seen.repeats,
                     WindowText(mWindow), seen.last));
}

void AlertBatch::Add(std::string line, bool dedup, Time now) {
    if (!dedup) {
        Push(std::move(line));
        return;
    }
    std::string key = AlertDedupKey(line);
    if (const auto it = mSeen.find(key); it != mSeen.end()) {
        if (now - it->second.first < mWindow) {
            ++it->second.repeats;
            it->second.last = std::move(line);
            return;
        }
        Summarise(it->second);
        mSeen.erase(it);
    } else if (mSeen.size() >= mMaxKeys) {
        const auto oldest = std::ranges::min_element(
            mSeen, {}, [](const auto& entry) { return entry.second.first; });
        Summarise(oldest->second);
        mSeen.erase(oldest);
    }
    mSeen.emplace(std::move(key), Seen{now, 0, {}});
    Push(std::move(line));
}

void AlertBatch::NoteDropped(std::size_t count) { mDropped += count; }

void AlertBatch::Expire(Time now) {
    for (auto it = mSeen.begin(); it != mSeen.end();) {
        if (now - it->second.first >= mWindow) {
            Summarise(it->second);
            it = mSeen.erase(it);
        } else {
            ++it;
        }
    }
}

void AlertBatch::FlushSummaries() {
    for (const auto& [key, seen] : mSeen) {
        Summarise(seen);
    }
    mSeen.clear();
}

std::optional<AlertBatch::Time> AlertBatch::NextExpiry() const {
    std::optional<Time> next;
    for (const auto& [key, seen] : mSeen) {
        if (seen.repeats > 0) {
            const Time end = seen.first + mWindow;
            next = next ? std::min(*next, end) : end;
        }
    }
    return next;
}

bool AlertBatch::Empty() const { return mLines.empty() && mDropped == 0; }

std::size_t AlertBatch::Size() const { return mLines.size() + mDropped; }

std::vector<std::string> AlertBatch::Take(std::size_t max_bytes) {
    if (mDropped > 0) {
        mLines.push_front(std::format("({} lines dropped: too many at once)",
                                      std::exchange(mDropped, 0)));
    }
    std::vector<std::string> taken;
    std::size_t used = 0;
    while (!mLines.empty()) {
        std::string line = EscapeLine(std::move(mLines.front()));
        const std::size_t need = line.size() + (taken.empty() ? 0 : 1);
        if (used + need <= max_bytes) {
            used += need;
            taken.push_back(std::move(line));
            mLines.pop_front();
            continue;
        }
        if (taken.empty()) {
            // One line longer than a message: send what fits of it.
            static constexpr std::string_view kCut = "...";
            const std::size_t room =
                max_bytes > kCut.size() ? max_bytes - kCut.size() : 0;
            taken.push_back(std::string(TruncateUtf8(line, room)) +
                            std::string(kCut));
            mLines.pop_front();
        } else {
            mLines.front() = std::move(line);
        }
        break;
    }
    return taken;
}

void AlertBatch::PutBack(std::vector<std::string> lines) {
    mLines.insert(mLines.begin(), std::make_move_iterator(lines.begin()),
                  std::make_move_iterator(lines.end()));
}

// --- Alerter ---------------------------------------------------------------

struct Alerter::Core {
    struct Item {
        std::string text;
        bool dedup = true;
    };

    std::shared_ptr<HttpClient> http;
    std::string url;
    AlerterOptions options;

    // Guards intake, dropped, closed, webhook_disabled and wakeup flags.
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable nudge_ack;
    std::deque<Item> intake;
    std::size_t dropped = 0;
    bool closed = false;
    bool webhook_disabled = false;
    bool heartbeat_wake = false;
    bool nudged = false;
    bool worker_done = false;
    std::uint64_t nudge_seq = 0;
    std::uint64_t nudge_done = 0;

    std::atomic<std::int64_t> last_alive_ticks{0};
    std::atomic<bool> alive_seen{false};
    std::atomic<bool> alive_stalled{false};

    Clock::time_point Now() const {
        return options.clock ? options.clock() : Clock::now();
    }

    Clock::time_point LastAlive() const noexcept {
        return Clock::time_point(Clock::duration(
            last_alive_ticks.load(std::memory_order_seq_cst)));
    }

    std::chrono::milliseconds MaxLag() const noexcept {
        return options.heartbeat_max_lag > std::chrono::milliseconds::zero()
                   ? options.heartbeat_max_lag
                   : options.heartbeat_interval;
    }

    // Never blocks for long, never throws: called while logging.
    void Queue(std::string text, bool dedup) noexcept {
        try {
            {
                std::lock_guard lock(mutex);
                if (closed || webhook_disabled) {
                    return;
                }
                if (intake.size() >= options.queue_capacity) {
                    ++dropped;
                    return;
                }
                intake.push_back(Item{std::move(text), dedup});
            }
            wake.notify_one();
        } catch (...) {
        }
    }

    std::size_t Budget() const {
        const std::size_t overhead =
            FormatAlertMessage(options.header, {std::string()}).size();
        return options.max_message_bytes > overhead
                   ? options.max_message_bytes - overhead
                   : 0;
    }

    types::Result<void> Post(const std::vector<std::string>& lines) {
        HttpRequest request;
        request.method = HttpMethod::kPost;
        request.url = url;
        // Errors and logs name the request by this, never by the URL.
        request.label = "discord webhook";
        request.headers["Content-Type"] = "application/json";
        request.body =
            DiscordWebhookBody(FormatAlertMessage(options.header, lines));
        auto sent = http->Send(request);
        if (!sent) {
            types::Error error = sent.error();
            error.message = RedactAlert(error.message, options.secrets);
            return std::unexpected(std::move(error));
        }
        return {};
    }

    types::Result<void> Ping() {
        HttpRequest request;
        request.method = HttpMethod::kGet;
        request.url = options.heartbeat_url;
        // Errors and logs name the request by this, never by the URL.
        request.label = "heartbeat";
        auto sent = http->Send(request);
        if (!sent) {
            types::Error error = sent.error();
            error.message = RedactAlert(error.message, options.secrets);
            return std::unexpected(std::move(error));
        }
        return {};
    }

    // Between posts; shorter once closing, but still inside Discord's 5
    // posts in 2 s, so a backlog does not run into 429s.
    std::chrono::milliseconds Gap(bool closing) const {
        constexpr std::chrono::milliseconds kClosingGap{500};
        return closing ? std::min(options.min_gap, kClosingGap)
                       : options.min_gap;
    }

    // On the worker, so not posted itself.
    static void Unsent(std::size_t count) {
        if (count > 0) {
            spdlog::warn("alerts: stopping with {} line(s) not sent", count);
        }
    }

    void Run();
};

void Alerter::Core::Run() {
    struct ExitGuard {
        Core& core;
        ~ExitGuard() {
            {
                std::lock_guard lock(core.mutex);
                core.worker_done = true;
            }
            core.nudge_ack.notify_all();
        }
    } on_exit{*this};

    tOnAlertWorker = true;
    AlertBatch batch(options.dedup_window);
    Clock::time_point next_post{};
    std::chrono::milliseconds backoff{0};
    // Whether next_post is only min_gap after a post, which closing skips,
    // rather than a retry's wait, which it keeps to.
    bool gap_only = true;
    bool failing = false;
    bool seen_close = false;
    Clock::time_point close_deadline{};

    bool heartbeat_disabled = options.heartbeat_url.empty();
    bool heartbeat_started = false;
    bool heartbeat_stalled = false;
    bool heartbeat_failing = false;
    std::chrono::milliseconds heartbeat_backoff{0};
    Clock::time_point next_heartbeat{};
    const auto max_lag = MaxLag();
    std::uint64_t ack_nudge = 0;
    // A notice from this thread straight into the batch (Discord only):
    // the sink drops what this thread logs.
    const auto notice = [&](std::string text, Clock::time_point at) {
        if (webhook_disabled) {
            return;
        }
        try {
            batch.Add(RedactAlert(text, options.secrets), false, at);
        } catch (...) {
            batch.NoteDropped(1);
        }
    };

    for (;;) {
        if (seen_close && (webhook_disabled || batch.Empty())) {
            return;  // all posted; nothing more can be queued
        }
        std::deque<Item> items;
        std::size_t lost = 0;
        {
            std::unique_lock lock(mutex);
            if (nudge_done < ack_nudge) {
                nudge_done = ack_nudge;
                nudge_ack.notify_all();
            }
            if (webhook_disabled && heartbeat_disabled) {
                return;
            }
            if (!heartbeat_disabled && !seen_close) {
                if (!heartbeat_started &&
                    alive_seen.load(std::memory_order_acquire)) {
                    heartbeat_started = true;
                    next_heartbeat = Now();
                } else if (heartbeat_started && heartbeat_stalled &&
                           Now() - LastAlive() <= max_lag) {
                    next_heartbeat = Now();
                }
            }
            std::optional<Clock::time_point> until;
            if (!webhook_disabled && !batch.Empty()) {
                until = next_post;
            }
            if (!webhook_disabled) {
                if (const auto expiry = batch.NextExpiry()) {
                    until = until ? std::min(*until, *expiry) : *expiry;
                }
            }
            if (!heartbeat_disabled && !seen_close && heartbeat_started &&
                (!heartbeat_stalled || Now() - LastAlive() <= max_lag)) {
                until =
                    until ? std::min(*until, next_heartbeat) : next_heartbeat;
            }
            if (seen_close) {
                until =
                    until ? std::min(*until, close_deadline) : close_deadline;
            }
            const auto ready = [&] {
                return !intake.empty() || (closed && !seen_close) ||
                       heartbeat_wake || nudged || (until && Now() >= *until);
            };
            if (options.clock || !until) {
                wake.wait(lock, ready);
            } else {
                wake.wait_until(lock, *until, ready);
            }
            ack_nudge = nudge_seq;
            heartbeat_wake = false;
            nudged = false;
            items.swap(intake);
            lost = std::exchange(dropped, 0);
            if (closed && !seen_close) {
                seen_close = true;
                close_deadline = Now() + options.close_timeout;
                if (gap_only) {
                    next_post = {};
                }
            }
        }

        auto now = Now();
        if (!heartbeat_disabled && !seen_close) {
            if (!heartbeat_started &&
                alive_seen.load(std::memory_order_acquire)) {
                heartbeat_started = true;
                next_heartbeat = now;
            }
            if (heartbeat_stalled && now - LastAlive() <= max_lag) {
                heartbeat_stalled = false;
                alive_stalled.store(false, std::memory_order_seq_cst);
                spdlog::info(
                    "alerts: main loop turned again; resuming heartbeat");
                next_heartbeat = now;
            }
            if (heartbeat_started && !heartbeat_stalled &&
                now >= next_heartbeat) {
                const auto age = now - LastAlive();
                if (age > max_lag) {
                    alive_stalled.store(true, std::memory_order_seq_cst);
                    if (now - LastAlive() > max_lag) {
                        heartbeat_stalled = true;
                        const auto secs =
                            std::chrono::duration_cast<std::chrono::seconds>(
                                age)
                                .count();
                        spdlog::warn(
                            "alerts: main loop has not turned for {} s; "
                            "pausing heartbeat",
                            secs);
                        notice(std::format("heartbeat paused: main loop "
                                           "has not turned for {} s",
                                           secs),
                               now);
                    } else {
                        alive_stalled.store(false, std::memory_order_seq_cst);
                    }
                }
                if (!heartbeat_stalled) {
                    const auto pinged = Ping();
                    now = Now();
                    if (pinged) {
                        if (heartbeat_failing) {
                            heartbeat_failing = false;
                            spdlog::info("alerts: heartbeat recovered");
                        }
                        heartbeat_backoff = std::chrono::milliseconds::zero();
                        next_heartbeat = now + options.heartbeat_interval;
                    } else {
                        const types::Error& error = pinged.error();
                        if (error.category == types::ErrorCategory::kAuth ||
                            error.category == types::ErrorCategory::kNotFound ||
                            (error.category ==
                                 types::ErrorCategory::kRejected &&
                             error.http_status && *error.http_status == 400)) {
                            // Logged, and queued as a notice too, because
                            // the sink ignores what this thread logs.
                            // A 404 is usually a check that does not exist,
                            // which Healthchecks will never report.
                            spdlog::error(
                                "alerts: heartbeat refused ({}); no more "
                                "heartbeats this run",
                                error.ToString());
                            notice(std::format(
                                       "heartbeat refused ({}): no more "
                                       "heartbeats this run, so this process "
                                       "is not monitored; check "
                                       "heartbeat_slug, heartbeat_ping_key "
                                       "and that the check exists",
                                       error.ToString()),
                                   now);
                            heartbeat_disabled = true;
                            alive_stalled.store(false,
                                                std::memory_order_relaxed);
                        } else {
                            std::chrono::milliseconds wait;
                            if (error.category ==
                                types::ErrorCategory::kRateLimit) {
                                const auto floor =
                                    std::min<std::chrono::milliseconds>(
                                        std::chrono::seconds(1),
                                        options.heartbeat_interval);
                                wait = std::clamp(
                                    error.retry_after.value_or(
                                        std::chrono::seconds(10)),
                                    floor, options.heartbeat_interval);
                            } else {
                                const auto base =
                                    std::min<std::chrono::milliseconds>(
                                        std::chrono::seconds(10),
                                        options.heartbeat_interval);
                                heartbeat_backoff =
                                    heartbeat_backoff ==
                                            std::chrono::milliseconds::zero()
                                        ? base
                                        : std::min<std::chrono::milliseconds>(
                                              heartbeat_backoff * 2,
                                              options.heartbeat_interval);
                                wait = heartbeat_backoff;
                            }
                            if (!heartbeat_failing) {
                                heartbeat_failing = true;
                                spdlog::warn(
                                    "alerts: heartbeat failed ({}); retrying",
                                    error.ToString());
                            }
                            next_heartbeat = now + wait;
                        }
                    }
                }
            }
        }

        if (webhook_disabled) {
            if (seen_close || heartbeat_disabled) {
                return;
            }
            continue;
        }

        batch.NoteDropped(lost);
        for (auto& item : items) {
            try {
                batch.Add(RedactAlert(item.text, options.secrets), item.dedup,
                          now);
            } catch (...) {
                // Nothing unredacted may go, and the worker may not die.
                batch.NoteDropped(1);
            }
        }
        batch.Expire(now);
        if (seen_close) {
            batch.FlushSummaries();
            if (batch.Empty()) {
                return;
            }
            // Out of time, or waiting on a retry that would come too late.
            if (now >= close_deadline || next_post >= close_deadline) {
                Unsent(batch.Size());
                return;
            }
        }
        if (batch.Empty() || now < next_post) {
            continue;
        }
        auto lines = batch.Take(Budget());
        const auto posted = Post(lines);
        const auto after = Now();
        if (posted) {
            if (failing) {
                failing = false;
                spdlog::info("alerts: posting to Discord again");
            }
            backoff = std::chrono::milliseconds::zero();
            gap_only = true;
            next_post = after + Gap(seen_close);
            continue;
        }
        const types::Error& error = posted.error();
        if (error.category == types::ErrorCategory::kAuth ||
            error.category == types::ErrorCategory::kNotFound) {
            // The webhook was deleted or its token is wrong: retrying cannot
            // help, and the rest of the run would only fail the same way.
            std::size_t unsent = lines.size() + batch.Size();
            {
                std::lock_guard lock(mutex);
                webhook_disabled = true;
                unsent += intake.size() + dropped;
                intake.clear();
                dropped = 0;
            }
            batch = AlertBatch(options.dedup_window);
            spdlog::warn(
                "alerts: Discord refused the webhook ({}); no more alerts this "
                "run ({} line(s) not sent)",
                error.ToString(), unsent);
            if (seen_close || heartbeat_disabled) {
                return;
            }
            continue;
        }
        if (error.category == types::ErrorCategory::kRejected &&
            error.http_status && *error.http_status >= 400 &&
            *error.http_status < 500 && *error.http_status != 408) {
            // Discord refused this message itself (a 400: too long, say):
            // the same post would fail forever and hold back every line
            // behind it, so it is dropped and the next is tried.
            spdlog::warn(
                "alerts: Discord rejected a message ({}); {} line(s) dropped",
                error.ToString(), lines.size());
            gap_only = true;
            next_post = after + Gap(seen_close);
            continue;
        }
        batch.PutBack(std::move(lines));
        std::chrono::milliseconds wait;
        if (error.category == types::ErrorCategory::kRateLimit) {
            wait = error.retry_after.value_or(std::chrono::seconds(5));
        } else {
            backoff = backoff == std::chrono::milliseconds::zero()
                          ? std::chrono::milliseconds(std::chrono::seconds(5))
                          : std::min<std::chrono::milliseconds>(
                                backoff * 2, std::chrono::seconds(60));
            wait = backoff;
        }
        if (!failing) {
            failing = true;
            spdlog::warn("alerts: could not post to Discord ({}); retrying",
                         error.ToString());
        }
        gap_only = false;
        next_post = after + wait;
        if (seen_close && next_post >= close_deadline) {
            Unsent(batch.Size());
            return;
        }
    }
}

namespace {

class AlertSink final : public spdlog::sinks::base_sink<std::mutex> {
   public:
    explicit AlertSink(std::shared_ptr<Alerter::Core> core)
        : mCore(std::move(core)) {}

   protected:
    // Must not log (spdlog would come back here, onto a mutex it holds) and
    // must not throw.
    void sink_it_(const spdlog::details::log_msg& msg) override {
        if (tOnAlertWorker) {
            return;
        }
        try {
            const auto level = spdlog::level::to_string_view(msg.level);
            const auto when =
                std::chrono::floor<std::chrono::seconds>(msg.time);
            mCore->Queue(
                std::format(
                    "{:%H:%M:%S}Z {}: {}", when,
                    std::string_view(level.data(), level.size()),
                    std::string_view(msg.payload.data(), msg.payload.size())),
                true);
        } catch (...) {
        }
    }
    void flush_() override {}

   private:
    std::shared_ptr<Alerter::Core> mCore;
};

}  // namespace

Alerter::Alerter(std::shared_ptr<HttpClient> http, std::string webhook_url,
                 AlerterOptions options)
    : mCore(std::make_shared<Core>()) {
    if (!http) {
        throw std::invalid_argument("alerts: http client is null");
    }
    if (webhook_url.empty() && options.heartbeat_url.empty()) {
        throw std::invalid_argument(
            "alerts: neither webhook_url nor heartbeat_url is set");
    }
    if (!webhook_url.empty() && !IsHttpsOrLoopbackUrl(webhook_url, true)) {
        throw std::invalid_argument("alerts: invalid webhook URL");
    }
    if (!options.heartbeat_url.empty()) {
        if (!IsHeartbeatUrl(options.heartbeat_url)) {
            throw std::invalid_argument("alerts: invalid heartbeat URL");
        }
        if (options.heartbeat_interval <= std::chrono::milliseconds::zero()) {
            throw std::invalid_argument(
                "alerts: heartbeat_interval must be positive");
        }
    }
    std::erase_if(options.secrets,
                  [](const std::string& secret) { return secret.empty(); });
    if (!webhook_url.empty()) {
        options.secrets.push_back(webhook_url);
        // And its parts, should a line quote the token or <id>/<token> alone.
        if (const auto at = webhook_url.find("/webhooks/");
            at != std::string::npos) {
            const std::string path = webhook_url.substr(at + 10);
            options.secrets.push_back(path);
            if (const auto slash = path.find('/'); slash != std::string::npos) {
                options.secrets.push_back(path.substr(slash + 1));
            }
        }
    }
    if (!options.heartbeat_url.empty()) {
        options.secrets.push_back(options.heartbeat_url);
        const auto scheme = options.heartbeat_url.find("://");
        if (scheme != std::string::npos) {
            if (const auto slash =
                    options.heartbeat_url.find('/', scheme + 3);
                slash != std::string::npos) {
                const std::string path = options.heartbeat_url.substr(slash);
                if (path.size() >= 6) {
                    options.secrets.push_back(path);
                }
            }
        }
    }
    mCore->http = std::move(http);
    mCore->webhook_disabled = webhook_url.empty();
    mCore->url = std::move(webhook_url);
    mCore->options = std::move(options);
    mWorker = std::thread([core = mCore] { core->Run(); });
}

Alerter::~Alerter() { Close(); }

std::shared_ptr<spdlog::sinks::sink> Alerter::Sink() {
    return std::make_shared<AlertSink>(mCore);
}

void Alerter::Notify(std::string_view text) noexcept {
    try {
        mCore->Queue(std::string(text), false);
    } catch (...) {
    }
}

void Alerter::NoteAlive() noexcept {
    try {
        const auto ticks = mCore->Now().time_since_epoch().count();
        mCore->last_alive_ticks.store(ticks, std::memory_order_seq_cst);
        const bool first =
            !mCore->alive_seen.load(std::memory_order_relaxed) &&
            !mCore->alive_seen.exchange(true, std::memory_order_acq_rel);
        if (first || mCore->alive_stalled.load(std::memory_order_seq_cst)) {
            {
                std::lock_guard lock(mCore->mutex);
                mCore->heartbeat_wake = true;
            }
            mCore->wake.notify_one();
        }
    } catch (...) {
    }
}

void Alerter::Wake() noexcept {
    std::unique_lock lock(mCore->mutex);
    if (mCore->worker_done) {
        return;
    }
    const std::uint64_t target = ++mCore->nudge_seq;
    mCore->nudged = true;
    mCore->wake.notify_one();
    mCore->nudge_ack.wait(lock, [&] {
        return mCore->worker_done || mCore->nudge_done >= target;
    });
}

void Alerter::Close() {
    {
        std::lock_guard lock(mCore->mutex);
        mCore->closed = true;
    }
    mCore->wake.notify_one();
    if (mWorker.joinable()) {
        mWorker.join();
        // The sink stays on the logger to the end of the process, holding
        // the Core: release the HTTP client (its curl handles) and the
        // secrets now, while main() runs, not in static destruction.
        mCore->http.reset();
        mCore->url.clear();
        mCore->options.heartbeat_url.clear();
        mCore->options.secrets.clear();
    }
}

types::Result<void> Alerter::SendNow(std::string_view text) {
    if (!mCore->http) {
        return types::MakeError(types::ErrorCategory::kInvalidArgument,
                                "alerts: closed");
    }
    if (mCore->url.empty()) {
        return types::MakeError(types::ErrorCategory::kInvalidArgument,
                                "alerts: no Discord webhook configured");
    }
    AlertBatch one(std::chrono::milliseconds::zero());
    one.Add(RedactAlert(text, mCore->options.secrets), false, mCore->Now());
    return mCore->Post(one.Take(mCore->Budget()));
}

types::Result<void> Alerter::SendHeartbeat() {
    if (!mCore->http) {
        return types::MakeError(types::ErrorCategory::kInvalidArgument,
                                "alerts: closed");
    }
    if (mCore->options.heartbeat_url.empty()) {
        return types::MakeError(types::ErrorCategory::kInvalidArgument,
                                "alerts: no heartbeat URL configured");
    }
    return mCore->Ping();
}

}  // namespace kestrel::net
