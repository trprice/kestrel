#include "kestrel/types/time.hpp"

#include <chrono>
#include <cstdint>
#include <string>

#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using types::ErrorCategory;

TEST(Time, EpochAndPreEpochConversions) {
    const auto epoch = types::FromEpochMillis(0);
    EXPECT_EQ(epoch, types::FromEpochSeconds(0));
    EXPECT_EQ(types::ToEpochMillis(epoch), 0);
    EXPECT_EQ(types::ToEpochSeconds(epoch), 0);
    EXPECT_EQ(types::FormatIso8601(epoch), "1970-01-01T00:00:00.000Z");

    const auto day2 = types::FromEpochSeconds(86'400);
    EXPECT_EQ(types::ToEpochMillis(day2), 86'400'000);
    EXPECT_EQ(types::FormatIso8601(day2), "1970-01-02T00:00:00.000Z");

    // Pre-epoch instants floor rather than truncate toward zero.
    const auto minus_1ms = types::FromEpochMillis(-1);
    EXPECT_EQ(types::ToEpochMillis(minus_1ms), -1);
    EXPECT_EQ(types::ToEpochSeconds(minus_1ms), -1);
    EXPECT_EQ(types::FormatIso8601(minus_1ms), "1969-12-31T23:59:59.999Z");

    const auto minus_1s = types::FromEpochMillis(-1'000);
    EXPECT_EQ(types::ToEpochSeconds(minus_1s), -1);
    EXPECT_EQ(types::FormatIso8601(minus_1s), "1969-12-31T23:59:59.000Z");

    const auto minus_1001ms = types::FromEpochMillis(-1'001);
    EXPECT_EQ(types::ToEpochSeconds(minus_1001ms), -2);
    EXPECT_EQ(types::FormatIso8601(minus_1001ms), "1969-12-31T23:59:58.999Z");

    const auto before = std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now());
    const auto now = types::Now();
    const auto after = std::chrono::floor<std::chrono::milliseconds>(
        std::chrono::system_clock::now());
    EXPECT_GE(now, before);
    EXPECT_LE(now, after);
}

TEST(Time, FormatAndParseRoundTripAcrossErasAndCalendarEdges) {
    for (const char* canonical : {
             "0001-01-01T00:00:00.000Z",
             "1900-02-28T23:59:59.999Z",
             "1968-02-29T06:05:04.003Z",
             "1969-07-20T20:17:40.001Z",
             "1969-12-31T00:00:00.000Z",
             "1969-12-31T23:59:59.999Z",
             "1970-01-01T00:00:00.000Z",
             "1970-01-01T00:00:00.001Z",
             "1999-12-31T23:59:59.999Z",
             "2000-02-29T00:00:00.000Z",
             "2023-09-25T10:00:00.123Z",
             "2024-02-29T12:34:56.500Z",
             "2038-01-19T03:14:07.999Z",
             "2038-01-19T03:14:08.000Z",
             "2100-02-28T23:59:59.999Z",
             "2100-03-01T00:00:00.000Z",
             "2400-02-29T18:45:00.050Z",
             "9999-12-31T23:59:59.999Z",
         }) {
        auto parsed = types::ParseIso8601(canonical);
        ASSERT_OK(parsed);
        EXPECT_EQ(types::FormatIso8601(*parsed), canonical);
        const auto ms = types::ToEpochMillis(*parsed);
        EXPECT_EQ(types::FromEpochMillis(ms), *parsed);
    }

    EXPECT_EQ(
        types::ToEpochMillis(*types::ParseIso8601("2024-02-29T12:34:56.5Z")),
        1'709'210'096'500);

    // Every millisecond value 0..999 round-trips cleanly.
    const std::int64_t base_ms = -86'400'000;  // 1969-12-31T00:00:00Z
    for (int ms = 0; ms < 1000; ++ms) {
        const auto t = types::FromEpochMillis(base_ms + ms);
        const auto formatted = types::FormatIso8601(t);
        const auto reparsed = types::ParseIso8601(formatted);
        ASSERT_OK(reparsed);
        EXPECT_EQ(*reparsed, t) << formatted;
    }

    // Multi-decade step sweep across leap cycles and month boundaries.
    for (std::int64_t s = -63'158'400; s <= 2'524'608'000; s += 90'061) {
        const auto t = types::FromEpochMillis(s * 1000 + (s & 0x3ff) % 1000);
        const auto reparsed = types::ParseIso8601(types::FormatIso8601(t));
        ASSERT_OK(reparsed);
        EXPECT_EQ(*reparsed, t);
    }
}

TEST(Time, SubsecondFractionsOffsetsSeparatorsAndLeapSeconds) {
    // Variable-width sub-second fractions pad right and truncate past 3 digits.
    EXPECT_EQ(
        types::FormatIso8601(*types::ParseIso8601("2023-09-25T10:00:00Z")),
        "2023-09-25T10:00:00.000Z");
    EXPECT_EQ(
        types::FormatIso8601(*types::ParseIso8601("2023-09-25T10:00:00.5Z")),
        "2023-09-25T10:00:00.500Z");
    EXPECT_EQ(
        types::FormatIso8601(*types::ParseIso8601("2023-09-25T10:00:00.05Z")),
        "2023-09-25T10:00:00.050Z");
    EXPECT_EQ(
        types::FormatIso8601(*types::ParseIso8601("2023-09-25T10:00:00.005Z")),
        "2023-09-25T10:00:00.005Z");
    EXPECT_EQ(types::FormatIso8601(
                  *types::ParseIso8601("2023-09-25T10:00:00.123456Z")),
              "2023-09-25T10:00:00.123Z");
    EXPECT_EQ(types::FormatIso8601(
                  *types::ParseIso8601("2023-09-25T10:00:00.999999999Z")),
              "2023-09-25T10:00:00.999Z");

    // Space separator (PostgreSQL TIMESTAMPTZ output).
    EXPECT_EQ(*types::ParseIso8601("2026-11-05 14:30:00.25Z"),
              *types::ParseIso8601("2026-11-05T14:30:00.250Z"));

    // UTC offsets (+HH:MM, -HH:MM, +HHMM, -HHMM), including date and leap
    // crossings.
    EXPECT_EQ(*types::ParseIso8601("2026-11-05T09:30:00-05:00"),
              *types::ParseIso8601("2026-11-05T14:30:00Z"));
    EXPECT_EQ(*types::ParseIso8601("2026-11-05T20:00:00+0530"),
              *types::ParseIso8601("2026-11-05T14:30:00Z"));
    EXPECT_EQ(*types::ParseIso8601("2026-11-05T14:30:00+00:00"),
              *types::ParseIso8601("2026-11-05T14:30:00Z"));
    EXPECT_EQ(*types::ParseIso8601("2026-11-05T14:30:00-0000"),
              *types::ParseIso8601("2026-11-05T14:30:00Z"));
    EXPECT_EQ(*types::ParseIso8601("2024-03-01T01:30:00+03:00"),
              *types::ParseIso8601("2024-02-29T22:30:00Z"));
    EXPECT_EQ(*types::ParseIso8601("2024-02-28T22:30:00-03:00"),
              *types::ParseIso8601("2024-02-29T01:30:00Z"));
    EXPECT_EQ(*types::ParseIso8601("2026-01-01T23:59:00+23:59"),
              *types::ParseIso8601("2026-01-01T00:00:00Z"));
    EXPECT_EQ(*types::ParseIso8601("2025-12-31T00:00:00-23:59"),
              *types::ParseIso8601("2025-12-31T23:59:00Z"));

    // Leap second (:60) is accepted.
    auto leap_sec = types::ParseIso8601("2016-12-31T23:59:60Z");
    ASSERT_OK(leap_sec);
    EXPECT_EQ(*leap_sec, *types::ParseIso8601("2017-01-01T00:00:00Z"));
}

TEST(Time, ParseTimestampTakesADateOrAFullTime) {
    EXPECT_EQ(types::ToEpochSeconds(*types::ParseTimestamp("1970-01-01")), 0);
    EXPECT_EQ(types::ToEpochSeconds(*types::ParseTimestamp("1970-01-02")),
              86'400);
    EXPECT_EQ(types::ToEpochSeconds(*types::ParseTimestamp("1969-12-31")),
              -86'400);
    EXPECT_EQ(*types::ParseTimestamp("2024-02-29"),
              *types::ParseIso8601("2024-02-29T00:00:00Z"));
    EXPECT_EQ(*types::ParseTimestamp("2024-02-29T12:34:56.5Z"),
              *types::ParseIso8601("2024-02-29T12:34:56.5Z"));
    EXPECT_EQ(*types::ParseTimestamp("2026-11-05T09:30:00-05:00"),
              *types::ParseIso8601("2026-11-05T14:30:00Z"));
}

TEST(Time, RejectsMalformedTimestampsAndInvalidDates) {
    for (const char* bad : {
             "",
             "garbage",
             "2023-09-25",
             // Non-leap February 29 and out-of-range calendar dates.
             "1900-02-29T00:00:00Z",
             "2023-02-29T00:00:00Z",
             "2100-02-29T00:00:00Z",
             "2024-02-30T00:00:00Z",
             "2024-04-31T00:00:00Z",
             "2024-06-31T00:00:00Z",
             "2024-09-31T00:00:00Z",
             "2024-11-31T00:00:00Z",
             "2024-00-01T00:00:00Z",
             "2024-13-01T00:00:00Z",
             "2024-01-00T00:00:00Z",
             "2024-01-32T00:00:00Z",
             // Out-of-range time components.
             "2024-01-01T24:00:00Z",
             "2024-01-01T00:60:00Z",
             "2024-01-01T00:00:61Z",
             // Missing digits after decimal point or wrong separators.
             "2024-01-01T00:00:00.Z",
             "2024-01-01T00:00:00.+00:00",
             "2024-01-01t00:00:00Z",
             "2024-01-01T00:00:00z",
             "2024/01/01T00:00:00Z",
             "2024-01-01_00:00:00Z",
             "2024-01-01T00-00:00Z",
             "2024-1-01T00:00:00Z",
             "+202-01-01T00:00:00Z",
             // Missing or malformed UTC offsets and trailing characters.
             "2023-09-25T10:00:00",
             "2026-11-05T09:30:00-5:00",
             "2026-11-05T09:30:00-05",
             "2026-11-05T09:30:00-24:00",
             "2026-11-05T09:30:00+2400",
             "2026-11-05T09:30:00+00:60",
             "2026-11-05T09:30:00+0060",
             "2026-11-05T09:30:00*05:00",
             "2026-11-05T09:30:00-05:00x",
             "2026-11-05T09:30:00Zx",
         }) {
        auto res = types::ParseIso8601(bad);
        ASSERT_FALSE(res.has_value()) << bad;
        EXPECT_EQ(res.error().category, ErrorCategory::kParse) << bad;
    }

    for (const char* bad_ts : {
             "",
             "2023-13-01",
             "2023-02-29",
             "1900-02-29",
             "2024/02/29",
             "20230925",
             "2023-09-25T10",
             "garbage!!!",
         }) {
        auto res = types::ParseTimestamp(bad_ts);
        ASSERT_FALSE(res.has_value()) << bad_ts;
        EXPECT_EQ(res.error().category, ErrorCategory::kParse) << bad_ts;
    }
}

}  // namespace
