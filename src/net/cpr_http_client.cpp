#include <cpr/cpr.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <system_error>

#include "kestrel/net/http_client.hpp"

namespace kestrel::net {

using types::ErrorCategory;

types::Error ErrorFromHttpStatus(const HttpResponse& response) {
    types::Error err;
    err.http_status = response.status;
    std::string snippet = response.body.substr(0, 200);
    err.message = "HTTP " + std::to_string(response.status) + ": " + snippet;
    if (response.status == 429 || response.status == 418) {
        // 418 is Binance's IP ban: not a rate-limit retry, but its Retry-After
        // says how long to stay away.
        err.category = response.status == 429 ? ErrorCategory::kRateLimit
                                              : ErrorCategory::kRejected;
        for (const auto& [k, v] : response.headers) {
            std::string lower = k;
            std::ranges::transform(lower, lower.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            if (lower == "retry-after") {
                // Seconds, which Discord gives with a fraction ("1.45"):
                // rounded up to the millisecond, so a retry is never early.
                double secs = 0;
                const auto [end, ec] =
                    std::from_chars(v.data(), v.data() + v.size(), secs);
                if (ec == std::errc() && std::isfinite(secs) && secs > 0) {
                    constexpr double kMaxRetryAfterSeconds = 86'400;
                    err.retry_after = std::chrono::milliseconds(
                        static_cast<std::int64_t>(std::ceil(
                            std::min(secs, kMaxRetryAfterSeconds) * 1000)));
                }
            }
        }
    } else if (response.status >= 500) {
        err.category = ErrorCategory::kServer;
    } else if (response.status == 401 || response.status == 403) {
        err.category = ErrorCategory::kAuth;
    } else if (response.status == 404) {
        err.category = ErrorCategory::kNotFound;
    } else {
        err.category = ErrorCategory::kRejected;
    }
    return err;
}

CprHttpClient::CprHttpClient(std::chrono::milliseconds timeout)
    : mTimeout(timeout) {}

CprHttpClient::~CprHttpClient() = default;

std::unique_ptr<cpr::Session> CprHttpClient::TakeSession() {
    {
        std::lock_guard lock(mMutex);
        if (!mIdle.empty()) {
            auto session = std::move(mIdle.back());
            mIdle.pop_back();
            return session;
        }
    }
    return std::make_unique<cpr::Session>();
}

void CprHttpClient::ReturnSession(std::unique_ptr<cpr::Session> session) {
    std::lock_guard lock(mMutex);
    if (mIdle.size() < kMaxIdleSessions) {
        mIdle.push_back(std::move(session));
    }
}

types::Result<HttpResponse> CprHttpClient::Send(const HttpRequest& request) {
    cpr::Parameters params;
    for (const auto& [k, v] : request.query) params.Add({k, v});
    cpr::Header headers;
    for (const auto& [k, v] : request.headers) headers[k] = v;

    // A reused session keeps what the last request set, so everything a
    // request can set is set every time: the parameters (empty with a raw
    // query), the headers, and the body or its removal.
    auto session = TakeSession();
    if (request.raw_query.empty()) {
        session->SetUrl(cpr::Url{request.url});
        session->SetParameters(params);
    } else {
        session->SetUrl(cpr::Url{request.url + "?" + request.raw_query});
        session->SetParameters(cpr::Parameters{});
    }
    session->SetHeader(headers);
    // Venue REST endpoints never redirect, and libcurl forwards custom headers
    // (API-Key, API-Sign, X-MBX-APIKEY) across redirects to other hosts: refuse
    // 3xx redirects rather than follow them.
    session->SetRedirect(cpr::Redirect{false});
    const auto timeout = request.timeout.value_or(mTimeout);
    session->SetTimeout(
        cpr::Timeout{static_cast<std::int32_t>(timeout.count())});
    if (request.body.empty()) {
        session->RemoveContent();
    } else {
        session->SetBody(cpr::Body{request.body});
    }

    cpr::Response r;
    switch (request.method) {
        case HttpMethod::kGet:
            r = session->Get();
            break;
        case HttpMethod::kPost:
            r = session->Post();
            break;
        case HttpMethod::kDelete:
            r = session->Delete();
            break;
    }

    if (r.error) {
        // The connection may be half-dead: start the next request afresh.
        const auto category = r.error.code == cpr::ErrorCode::OPERATION_TIMEDOUT
                                  ? ErrorCategory::kTimeout
                                  : ErrorCategory::kNetwork;
        return types::MakeError(category, "request to " + request.Label() +
                                              " failed: " + r.error.message);
    }

    ReturnSession(std::move(session));
    HttpResponse out;
    out.status = static_cast<int>(r.status_code);
    out.body = std::move(r.text);
    for (const auto& [k, v] : r.header) out.headers[k] = v;
    if (out.status < 200 || out.status >= 300) {
        return std::unexpected(ErrorFromHttpStatus(out));
    }
    return out;
}

std::shared_ptr<HttpClient> SharedHttpClient() {
    static std::once_flag curl_init;
    std::call_once(curl_init, [] { (void)cpr::Session{}; });

    static std::mutex mutex;
    static std::weak_ptr<HttpClient> weak;
    std::lock_guard lock(mutex);
    if (auto shared = weak.lock()) {
        return shared;
    }
    auto shared = std::make_shared<CprHttpClient>();
    weak = shared;
    return shared;
}

}  // namespace kestrel::net
