#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace kestrel::trading {

namespace detail {

inline bool AllPositiveDigits(std::string_view text) {
    if (text.empty() || text[0] == '0') {
        return false;
    }
    return std::ranges::all_of(
        text, [](char c) { return c >= '0' && c <= '9'; });
}

inline bool AllAlphanumeric(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    return std::ranges::all_of(text, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9');
    });
}

inline bool AllClientChars(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    return std::ranges::all_of(text, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

}  // namespace detail

// Prefix stamped onto generated client order IDs when `run_id` is active:
// "kst-<run_id>-<tag4>-". `tag4` is a 4-character per-process random tag so
// two databases (or a restored backup) handing out the same `run_id` on one
// account never collide on client order IDs.
inline std::string FormatRunClientOrderIdPrefix(std::int64_t run_id,
                                                std::string_view tag4) {
    return "kst-" + std::to_string(run_id) + "-" + std::string(tag4) + "-";
}

// Formats "kst-<run_id>-<tag4>-<seq>" when it fits within `max_length` (18 on
// Kraken, 36 on Binance.US; "kst-999-a1b2-99999" is 18 chars). Returns nullopt
// if `run_id <= 0`, `seq == 0`, `tag4` is not 4 alphanumeric characters, or
// the ID would exceed `max_length`, in which case the venue logs a warning
// once and falls back to its unrecorded random-tag form.
inline std::optional<std::string> FormatRunClientOrderId(
    std::int64_t run_id, std::string_view tag4, std::uint64_t seq,
    std::size_t max_length) {
    if (run_id <= 0 || seq == 0 || tag4.size() != 4 ||
        !detail::AllAlphanumeric(tag4)) {
        return std::nullopt;
    }
    std::string id =
        FormatRunClientOrderIdPrefix(run_id, tag4) + std::to_string(seq);
    if (id.size() > max_length) {
        return std::nullopt;
    }
    return id;
}

// Whether `client_order_id` carries a Kestrel-generated prefix ("kst-..." or
// Kraken's unrecorded "kst<5-char-tag><seq>").
inline bool IsKestrelClientOrderId(std::string_view client_order_id) {
    if (client_order_id.starts_with("kst-")) {
        return detail::AllClientChars(client_order_id.substr(4));
    }
    if (client_order_id.starts_with("kst") && client_order_id.size() >= 9 &&
        client_order_id.size() <= 18) {
        const std::string_view tag = client_order_id.substr(3, 5);
        const std::string_view seq = client_order_id.substr(8);
        const bool ok_tag = std::ranges::all_of(tag, [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        });
        return ok_tag && detail::AllPositiveDigits(seq);
    }
    return false;
}

// Extracts `run_id` from "kst-<run_id>-<tag4>-<seq>" (or legacy
// "kst-<run_id>-<seq>"). Returns nullopt for non-numeric random tags
// ("kst-<tag>-<seq>") and non-Kestrel IDs.
inline std::optional<std::int64_t> ParseClientOrderRunId(
    std::string_view client_order_id) {
    if (!client_order_id.starts_with("kst-")) {
        return std::nullopt;
    }
    const std::string_view rest = client_order_id.substr(4);
    const auto sep1 = rest.find('-');
    if (sep1 == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view run_text = rest.substr(0, sep1);
    if (!detail::AllPositiveDigits(run_text)) {
        return std::nullopt;
    }
    const std::string_view after_run = rest.substr(sep1 + 1);
    const auto sep2 = after_run.find('-');
    std::string_view seq_text = after_run;
    if (sep2 != std::string_view::npos) {
        const std::string_view tag4 = after_run.substr(0, sep2);
        seq_text = after_run.substr(sep2 + 1);
        if (tag4.size() != 4 || !detail::AllAlphanumeric(tag4)) {
            return std::nullopt;
        }
    }
    if (!detail::AllPositiveDigits(seq_text)) {
        return std::nullopt;
    }
    std::int64_t run_id = 0;
    std::uint64_t seq = 0;
    const auto [r_end, r_ec] = std::from_chars(
        run_text.data(), run_text.data() + run_text.size(), run_id);
    const auto [s_end, s_ec] = std::from_chars(
        seq_text.data(), seq_text.data() + seq_text.size(), seq);
    if (r_ec != std::errc() || r_end != run_text.data() + run_text.size() ||
        s_ec != std::errc() || s_end != seq_text.data() + seq_text.size() ||
        run_id <= 0 || seq == 0) {
        return std::nullopt;
    }
    return run_id;
}

}  // namespace kestrel::trading
