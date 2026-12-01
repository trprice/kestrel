#pragma once

// Shared setup for the database tests: connect, migrate, and load the market
// data checked in under tests/data/market, so they need no venue credentials
// or network.

#include <cstdlib>
#include <fstream>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/db/bar_store.hpp"
#include "kestrel/db/database.hpp"
#include "kestrel/db/quote_store.hpp"
#include "kestrel/types/timeframe.hpp"
#include "test_helpers.hpp"

namespace kestrel::testing {

// Venues in the checked-in data are prefixed so loading them never touches
// real rows.
inline constexpr const char* kFixtureVenues[] = {"fixture-kraken",
                                                 "fixture-binanceus"};

inline std::string Env(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}

inline bool DatabaseConfigured() { return !Env("KESTREL_TEST_DBNAME").empty(); }

// A prefix unique to the currently running GTest case so parallel `ctest -j`
// processes never collide on shared venue, scope, or strategy rows.
inline std::string CurrentTestPrefix(std::string_view tag = "test") {
    std::string out(tag);
    if (const auto* info =
            ::testing::UnitTest::GetInstance()->current_test_info()) {
        out += '-';
        out += info->test_suite_name();
        out += '-';
        out += info->name();
    }
    for (char& c : out) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            c = '_';
        }
    }
    return out;
}

inline types::Result<db::ConnectionOptions> TestConnectionOptions() {
    const std::string dbname = Env("KESTREL_TEST_DBNAME");
    if (!dbname.ends_with("_test") &&
        Env("KESTREL_TEST_ALLOW_ANY_DB") != "1") {
        return types::MakeError(
            types::ErrorCategory::kInvalidArgument,
            "KESTREL_TEST_DBNAME must end in _test (or set "
            "KESTREL_TEST_ALLOW_ANY_DB=1): " +
                dbname);
    }
    db::ConnectionOptions options;
    options.dbname = dbname;
    options.host = Env("KESTREL_TEST_DBHOST");
    options.user = Env("KESTREL_TEST_DBUSER");
    options.password = Env("KESTREL_TEST_DBPASSWORD");
    if (const auto port = Env("KESTREL_TEST_DBPORT"); !port.empty()) {
        options.port = std::stoi(port);
    }
    return options;
}

// Connects to KESTREL_TEST_DBNAME, which must already exist with the
// timescaledb extension enabled (scripts/setup_test_database.sh does both),
// and applies the migrations.
inline types::Result<std::shared_ptr<db::Database>> ConnectTestDatabase() {
    auto options = TestConnectionOptions();
    if (!options) {
        return std::unexpected(options.error());
    }
    auto database = db::Database::Connect(*options);
    if (!database) {
        return std::unexpected(database.error());
    }
    std::shared_ptr<db::Database> shared = std::move(*database);
    // Serialize schema migration + compression-job unscheduling across
    // parallel `ctest -j` processes so no test starts inserting while the
    // first connection is still disabling background compression.
    if (auto locked = shared->Query("SELECT pg_advisory_lock(7452135902)");
        !locked) {
        return std::unexpected(locked.error());
    }
    const auto unlock = [&] {
        (void)shared->Query("SELECT pg_advisory_unlock(7452135902)");
    };
    if (auto migrated = shared->Migrate(); !migrated) {
        unlock();
        return std::unexpected(migrated.error());
    }
    // Migrate's background compression policy would compress the test data's
    // old chunks (1970, 2023) under tests written for plain ones: only an
    // uncompressed chunk rejects an upsert batch with a duplicate key, say.
    // The test database keeps the policies, which a test checks, but never
    // runs them; a test that wants a compressed chunk compresses it itself.
    // No-ops on TimescaleDB's Apache build, which has no compression.
    (void)shared->Query(
        "SELECT alter_job(job_id, scheduled => false) "
        "FROM timescaledb_information.jobs "
        "WHERE proc_name = 'policy_compression' AND scheduled "
        "AND hypertable_schema = current_schema()");
    // CompressedQuoteStoreTest uses dedicated chunks in [2015, 2017); leave
    // those alone so a parallel test connecting here does not decompress a
    // chunk mid-assertion.
    (void)shared->Query(
        "SELECT decompress_chunk(format('%I.%I', chunk_schema, chunk_name)"
        "::regclass, if_compressed => true) "
        "FROM timescaledb_information.chunks "
        "WHERE is_compressed AND hypertable_schema = current_schema() "
        "AND (range_end <= TIMESTAMPTZ '2015-01-01T00:00:00Z' "
        "     OR range_start >= TIMESTAMPTZ '2017-01-01T00:00:00Z')");
    unlock();
    return shared;
}

struct FixtureBars {
    std::string venue;
    types::Symbol symbol;
    types::Timeframe timeframe;
    std::vector<types::Bar> bars;
};

struct FixtureData {
    std::vector<FixtureBars> bars;
    std::vector<types::Quote> quotes;  // venue/symbol/seq already set
};

namespace detail {

inline std::vector<std::string> Split(const std::string& line) {
    std::vector<std::string> fields;
    std::stringstream ss(line);
    std::string field;
    while (std::getline(ss, field, ',')) {
        fields.push_back(field);
    }
    if (!line.empty() && line.back() == ',') {
        fields.emplace_back();
    }
    return fields;
}

inline std::optional<types::Decimal> OptDecimal(const std::string& text) {
    return text.empty() ? std::nullopt : std::optional(D(text.c_str()));
}

inline std::ifstream OpenData(const char* name) {
    std::ifstream in(std::string(KESTREL_TEST_DATA_DIR) + "/market/" + name);
    if (!in) {
        throw std::runtime_error(std::string("cannot open test data ") + name);
    }
    std::string header;
    std::getline(in, header);
    return in;
}

}  // namespace detail

// Parses tests/data/market/{bars,quotes}.csv. Throws if they are missing or
// malformed.
inline FixtureData ReadFixtureData() {
    FixtureData data;
    std::string line;

    auto bars = detail::OpenData("bars.csv");
    while (std::getline(bars, line)) {
        const auto f = detail::Split(line);
        if (f.size() != 9) {
            throw std::runtime_error("bad bars.csv row: " + line);
        }
        const auto timeframe = types::ParseTimeframe(f[2]);
        if (!timeframe) {
            throw std::runtime_error("bad timeframe: " + f[2]);
        }
        if (data.bars.empty() || data.bars.back().venue != f[0] ||
            data.bars.back().symbol != f[1] ||
            data.bars.back().timeframe != *timeframe) {
            data.bars.push_back({f[0], f[1], *timeframe, {}});
        }
        types::Bar b;
        b.open_time = types::FromEpochMillis(std::stoll(f[3]));
        b.open = D(f[4].c_str());
        b.high = D(f[5].c_str());
        b.low = D(f[6].c_str());
        b.close = D(f[7].c_str());
        b.volume = D(f[8].c_str());
        data.bars.back().bars.push_back(b);
    }

    auto quotes = detail::OpenData("quotes.csv");
    while (std::getline(quotes, line)) {
        const auto f = detail::Split(line);
        if (f.size() != 11) {
            throw std::runtime_error("bad quotes.csv row: " + line);
        }
        types::Quote q;
        q.venue = f[0];
        q.symbol = f[1];
        q.seq = std::stoll(f[2]);
        q.received_time = types::FromEpochMillis(std::stoll(f[3]));
        if (!f[4].empty()) {
            q.exchange_time = types::FromEpochMillis(std::stoll(f[4]));
        }
        q.bid = detail::OptDecimal(f[5]);
        q.bid_size = detail::OptDecimal(f[6]);
        q.ask = detail::OptDecimal(f[7]);
        q.ask_size = detail::OptDecimal(f[8]);
        q.last = detail::OptDecimal(f[9]);
        q.last_size = detail::OptDecimal(f[10]);
        data.quotes.push_back(std::move(q));
    }
    return data;
}

// Rewrites fixture venue names ("fixture-kraken", "fixture-binanceus") under
// `prefix` so each parallel test owns isolated rows.
inline std::pair<FixtureData, std::vector<std::string>> ScopeFixtureData(
    FixtureData data, std::string_view prefix) {
    const auto remap = [&](std::string_view venue) {
        if (venue == "fixture-kraken") {
            return std::string(prefix) + "-kraken";
        }
        if (venue == "fixture-binanceus") {
            return std::string(prefix) + "-binanceus";
        }
        return std::string(prefix) + "-" + std::string(venue);
    };
    for (auto& set : data.bars) {
        set.venue = remap(set.venue);
    }
    for (auto& q : data.quotes) {
        q.venue = remap(q.venue);
    }
    std::vector<std::string> venues = {std::string(prefix) + "-kraken",
                                       std::string(prefix) + "-binanceus"};
    return {std::move(data), std::move(venues)};
}

inline types::Result<void> DeleteFixtureVenues(
    const std::shared_ptr<db::Database>& database,
    std::span<const std::string> venues) {
    for (const auto& venue : venues) {
        for (const char* table : {"bars", "quotes"}) {
            if (auto r = database->Query(
                    std::string("DELETE FROM ") + table + " WHERE venue = $1",
                    {venue});
                !r) {
                return std::unexpected(r.error());
            }
        }
    }
    return {};
}

// Replaces `venues`' rows in `database` with `data`.
inline types::Result<void> LoadFixtureData(
    const std::shared_ptr<db::Database>& database, const FixtureData& data,
    std::span<const std::string> venues = {}) {
    std::vector<std::string> defaults;
    if (venues.empty()) {
        for (const char* v : kFixtureVenues) {
            defaults.emplace_back(v);
        }
        venues = defaults;
    }
    if (auto cleared = DeleteFixtureVenues(database, venues); !cleared) {
        return cleared;
    }
    db::BarStore bar_store(database);
    for (const auto& set : data.bars) {
        if (auto r = bar_store.Save(set.venue, set.symbol, set.timeframe,
                                    set.bars);
            !r) {
            return std::unexpected(r.error());
        }
    }
    db::QuoteStore quote_store(database);
    if (auto r = quote_store.Save(data.quotes); !r) {
        return std::unexpected(r.error());
    }
    return {};
}

}  // namespace kestrel::testing
