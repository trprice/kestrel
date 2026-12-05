// Database::Migrate's failure paths, with migrations made up for each test
// (MigrateTest), and checks of Kestrel's own migration list
// (MigrationListTest). MigrateTest's are integration tests and run only when
// KESTREL_TEST_DBNAME is set (see bar_store_test.cpp); MigrationListTest
// needs no database.
//
// Each test migrates a scratch schema of its own in the test database, first
// on its connections' search_path, so unqualified names (schema_migrations
// included) resolve there; the role cannot create databases. Every test
// migration also starts by checking that it runs in such a schema, so none
// can land in the test database's public schema, which the other suites
// share. The tests assume the timescaledb extension already exists in the
// test database (scripts/setup_test_database.sh creates it); otherwise
// Migrate's CREATE EXTENSION would put it in the scratch schema, to be
// dropped with it.

#include <gtest/gtest.h>

#include <cctype>
#include <chrono>
#include <cstddef>
#include <deque>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "db/migrations.hpp"
#include "db_fixture.hpp"
#include "error_lines.hpp"
#include "kestrel/db/database.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using namespace std::chrono_literals;

// Database::Migrate's advisory lock key (kMigrationLockKey).
constexpr const char* kMigrationLockKey = "7452135901";

constexpr std::string_view kSchemaPrefix = "migrate_test_";

constexpr const char* kGuard =
    "DO $$ BEGIN IF current_schema() NOT LIKE 'migrate\\_test\\_%' THEN "
    "RAISE EXCEPTION 'not a scratch schema: %', current_schema(); "
    "END IF; END $$;\n";

// Test migrations, each behind kGuard. Keeps their SQL alive for the
// db::Migration pointers.
class TestMigrations {
   public:
    TestMigrations& Add(int version, const char* name, std::string_view sql) {
        mSql.push_back(std::string(kGuard) + std::string(sql));
        mList.push_back({version, name, mSql.back().c_str()});
        return *this;
    }
    std::span<const db::Migration> Get() const { return mList; }

   private:
    std::deque<std::string> mSql;
    std::vector<db::Migration> mList;
};

// Whether `result` failed with `part` in its message.
::testing::AssertionResult ErrorHas(const types::Result<void>& result,
                                    std::string_view part) {
    if (result) {
        return ::testing::AssertionFailure() << "succeeded";
    }
    if (result.error().message.find(part) == std::string::npos) {
        return ::testing::AssertionFailure()
               << '"' << result.error().message << "\" lacks \"" << part
               << '"';
    }
    return ::testing::AssertionSuccess();
}

// Checked without a database, so CI catches a bad list without one.
TEST(MigrationListTest, VersionsIncreaseAndEveryMigrationIsNamed) {
    ASSERT_OK(db::CheckMigrationList(db::Migrations()));
    ASSERT_OK(db::CheckCompressionList(db::Compressions()));
    int previous = 0;
    for (const auto& m : db::Migrations()) {
        EXPECT_GT(m.version, previous);
        ASSERT_NE(m.name, nullptr);
        EXPECT_NE(std::string_view(m.name), "") << "migration " << m.version;
        ASSERT_NE(m.sql, nullptr);
        EXPECT_NE(std::string_view(m.sql), "") << "migration " << m.version;
        previous = m.version;
    }
}

TEST(MigrationListTest, RefusesMalformedMigrationsWithoutADatabase) {
    EXPECT_TRUE(db::CheckMigrationList({}).has_value());

    const db::Migration out_of_order[] = {
        {2, "create b", "CREATE TABLE b (x INT);"},
        {1, "create a", "CREATE TABLE a (x INT);"},
    };
    const db::Migration repeated[] = {
        {1, "create a", "CREATE TABLE a (x INT);"},
        {1, "create b", "CREATE TABLE b (x INT);"},
    };
    const db::Migration zero[] = {
        {0, "create a", "CREATE TABLE a (x INT);"},
    };
    const db::Migration negative[] = {
        {-1, "create a", "CREATE TABLE a (x INT);"},
    };
    for (const std::span<const db::Migration> bad :
         {std::span<const db::Migration>(out_of_order),
          std::span<const db::Migration>(repeated),
          std::span<const db::Migration>(zero),
          std::span<const db::Migration>(negative)}) {
        const auto failed = db::CheckMigrationList(bad);
        ASSERT_FALSE(failed);
        EXPECT_EQ(failed.error().category, types::ErrorCategory::kInternal);
        EXPECT_TRUE(ErrorHas(failed, "strictly increasing"));
    }

    const db::Migration null_name[] = {
        {1, nullptr, "CREATE TABLE a (x INT);"},
    };
    const db::Migration empty_name[] = {
        {1, "", "CREATE TABLE a (x INT);"},
    };
    const db::Migration blank_name[] = {
        {1, " \t\n", "CREATE TABLE a (x INT);"},
    };
    const db::Migration null_sql[] = {
        {1, "create a", nullptr},
    };
    const db::Migration empty_sql[] = {
        {1, "create a", ""},
    };
    const db::Migration blank_sql[] = {
        {1, "create a", "  \t\r\n "},
    };
    for (const std::span<const db::Migration> bad :
         {std::span<const db::Migration>(null_name),
          std::span<const db::Migration>(empty_name),
          std::span<const db::Migration>(blank_name),
          std::span<const db::Migration>(null_sql),
          std::span<const db::Migration>(empty_sql),
          std::span<const db::Migration>(blank_sql)}) {
        const auto failed = db::CheckMigrationList(bad);
        ASSERT_FALSE(failed);
        EXPECT_EQ(failed.error().category, types::ErrorCategory::kInternal);
        EXPECT_TRUE(ErrorHas(failed, "has no name or no SQL"));
    }
}

TEST(MigrationListTest, RefusesMalformedCompressionsWithoutADatabase) {
    EXPECT_TRUE(db::CheckCompressionList({}).has_value());
    const db::Compression good[] = {
        {"quotes", "venue, symbol", "received_time, seq", "2 days"},
    };
    EXPECT_TRUE(db::CheckCompressionList(good).has_value());

    const db::Compression bad_cases[][1] = {
        {{nullptr, "v", "t", "2 days"}},
        {{"", "v", "t", "2 days"}},
        {{" \t\n", "v", "t", "2 days"}},
        {{"ticks", nullptr, "t", "2 days"}},
        {{"ticks", "", "t", "2 days"}},
        {{"ticks", "  ", "t", "2 days"}},
        {{"ticks", "v", nullptr, "2 days"}},
        {{"ticks", "v", "", "2 days"}},
        {{"ticks", "v", "\t\n", "2 days"}},
        {{"ticks", "v", "t", nullptr}},
        {{"ticks", "v", "t", ""}},
        {{"ticks", "v", "t", "   "}},
    };
    for (const auto& bad : bad_cases) {
        const auto failed = db::CheckCompressionList(bad);
        ASSERT_FALSE(failed);
        EXPECT_EQ(failed.error().category, types::ErrorCategory::kInternal);
        EXPECT_TRUE(ErrorHas(failed, "compressions: entry 0"));
    }
}

// Migrate refuses a database that recorded another name for a version, so
// renaming a shipped migration would stop every database that has it.
// Never change these; listing later migrations here is optional.
TEST(MigrationListTest, ShippedMigrationsKeepTheirVersionsAndNames) {
    const std::vector<std::pair<int, std::string_view>> shipped = {
        {1, "create bars hypertable"},
        {2, "create quotes hypertable"},
        {3, "number quotes per venue and symbol"},
        {4, "create run, fill and P&L tables"},
        {5, "create venue latency table"},
        {6, "create account fill table"},
        {7, "create market trade hypertable"},
        {8, "record the taker side of the last trade in quotes"},
        {9, "create strategy state table"},
        {10, "drop redundant quote indexes"},
        {11, "create databento import ledger"},
        {12, "create bar flags table"},
        {13, "add wick bar flag kind"},
        {14, "create run orders table"},
        {15, "create order latency table"},
    };
    const auto& migrations = db::Migrations();
    ASSERT_GE(migrations.size(), shipped.size());
    for (std::size_t i = 0; i < shipped.size(); ++i) {
        EXPECT_EQ(migrations[i].version, shipped[i].first);
        EXPECT_EQ(std::string_view(migrations[i].name), shipped[i].second);
    }
}

class MigrateTest : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!kestrel::testing::DatabaseConfigured()) {
            GTEST_SKIP() << "KESTREL_TEST_DBNAME not set";
        }
        mSchema = std::string(kSchemaPrefix);
        const std::string_view test =
            ::testing::UnitTest::GetInstance()->current_test_info()->name();
        for (const char c : test) {
            mSchema +=
                static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        ASSERT_LE(mSchema.size(), 63U) << "PostgreSQL would truncate it";
        auto options = kestrel::testing::TestConnectionOptions();
        ASSERT_OK(options);
        mOptions = *options;
        // On the default search_path: checks name the scratch schema.
        auto admin = db::Database::Connect(mOptions);
        ASSERT_OK(admin);
        mAdmin = std::move(*admin);
        ASSERT_OK(mAdmin->Query("DROP SCHEMA IF EXISTS " + mSchema +
                                " CASCADE"));
        ASSERT_OK(mAdmin->Query("CREATE SCHEMA " + mSchema));
        mDatabase = ConnectScratch(mOptions);
        ASSERT_TRUE(mDatabase);
    }

    void TearDown() override {
        mDatabase.reset();
        if (mAdmin) {
            auto dropped = mAdmin->Query("DROP SCHEMA IF EXISTS " + mSchema +
                                         " CASCADE");
            EXPECT_TRUE(dropped.has_value()) << dropped.error().ToString();
        }
    }

    // A connection that migrates the scratch schema; null after a failure,
    // which the caller asserts on.
    std::unique_ptr<db::Database> ConnectScratch(
        const db::ConnectionOptions& options) {
        auto database = db::Database::Connect(options);
        EXPECT_TRUE(database.has_value()) << database.error().ToString();
        if (!database) {
            return nullptr;
        }
        auto path = (*database)->Query("SET search_path TO " + mSchema +
                                       ", public");
        EXPECT_TRUE(path.has_value()) << path.error().ToString();
        if (!path) {
            return nullptr;
        }
        return std::move(*database);
    }

    types::Result<void> Migrate(db::Database& database,
                                const TestMigrations& migrations,
                                std::span<const db::Compression> compressions =
                                    {}) {
        // A connection that reconnected since ConnectScratch would be back
        // on the default search_path, the shared public schema.
        auto schema = database.Query("SELECT current_schema()");
        if (!schema || schema->empty() || schema->front().front() != mSchema) {
            ADD_FAILURE() << "not on the scratch schema " << mSchema;
            return types::MakeError(types::ErrorCategory::kInternal,
                                    "not on the scratch schema");
        }
        return db::Migrate(database, migrations.Get(), compressions);
    }

    // The versions schema_migrations records, oldest first; empty without
    // the table.
    std::vector<int> Applied() {
        std::vector<int> versions;
        auto exists = mAdmin->Query("SELECT to_regclass($1) IS NOT NULL",
                                    {mSchema + ".schema_migrations"});
        EXPECT_TRUE(exists.has_value());
        if (!exists || exists->front().front() != "t") {
            return versions;
        }
        auto rows = mAdmin->Query("SELECT version FROM " + mSchema +
                                  ".schema_migrations ORDER BY version");
        EXPECT_TRUE(rows.has_value()) << rows.error().ToString();
        if (rows) {
            for (const auto& row : *rows) {
                versions.push_back(std::stoi(*row.front()));
            }
        }
        return versions;
    }

    bool Exists(const std::string& relation) {
        auto rows = mAdmin->Query("SELECT to_regclass($1) IS NOT NULL",
                                  {mSchema + "." + relation});
        EXPECT_TRUE(rows.has_value()) << rows.error().ToString();
        return rows && rows->front().front() == "t";
    }

    bool CompressionAvailable() {
        auto rows = mAdmin->Query(
            "SELECT current_setting('timescaledb.license', true)");
        return rows && !rows->empty() && rows->front().front() == "timescale";
    }

    std::string mSchema;
    db::ConnectionOptions mOptions;
    std::unique_ptr<db::Database> mAdmin;
    std::unique_ptr<db::Database> mDatabase;
};

TEST_F(MigrateTest, AppliesEachMigrationOnceToAFreshSchema) {
    TestMigrations migrations;
    migrations.Add(1, "create a", "CREATE TABLE a (x INT);")
        .Add(2, "it's quoted", "CREATE TABLE b (x INT);");
    ASSERT_OK(Migrate(*mDatabase, migrations));
    EXPECT_EQ(Applied(), (std::vector<int>{1, 2}));
    EXPECT_TRUE(Exists("a"));
    EXPECT_TRUE(Exists("b"));
    auto name = mAdmin->Query("SELECT name FROM " + mSchema +
                              ".schema_migrations WHERE version = 2");
    ASSERT_OK(name);
    EXPECT_EQ(name->front().front(), "it's quoted");

    // CREATE TABLE without IF NOT EXISTS: running either again would fail.
    ASSERT_OK(Migrate(*mDatabase, migrations));
    EXPECT_EQ(Applied(), (std::vector<int>{1, 2}));
}

TEST_F(MigrateTest, AFailedStatementLeavesNothingOfItsMigration) {
    TestMigrations migrations;
    migrations.Add(1, "create a", "CREATE TABLE a (x INT);")
        .Add(2, "create b",
             "CREATE TABLE b (x INT);\nINSERT INTO b VALUES (1);\n"
             "SELECT 1 / 0;")
        .Add(3, "create c", "CREATE TABLE c (x INT);");
    auto failed = Migrate(*mDatabase, migrations);
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(failed, "migration 2 (create b): "));
    EXPECT_TRUE(ErrorHas(failed, "division by zero"));
    EXPECT_EQ(failed.error().provider_code, "22012");
    // The one before stays applied; the failed one and the one after it
    // are not.
    EXPECT_EQ(Applied(), (std::vector<int>{1}));
    EXPECT_TRUE(Exists("a"));
    EXPECT_FALSE(Exists("b"));
    EXPECT_FALSE(Exists("c"));

    // Fixed, the next run carries on from migration 2 on the same
    // connection.
    TestMigrations fixed;
    fixed.Add(1, "create a", "CREATE TABLE a (x INT);")
        .Add(2, "create b", "CREATE TABLE b (x INT);")
        .Add(3, "create c", "CREATE TABLE c (x INT);");
    ASSERT_OK(Migrate(*mDatabase, fixed));
    EXPECT_EQ(Applied(), (std::vector<int>{1, 2, 3}));
    EXPECT_TRUE(Exists("b"));
}

TEST_F(MigrateTest, AStatementThatCannotRunInATransactionFailsCleanly) {
    TestMigrations concurrently;
    concurrently.Add(1, "index concurrently",
                     "CREATE TABLE a (x INT);\n"
                     "CREATE INDEX CONCURRENTLY a_x ON a (x);");
    auto failed = Migrate(*mDatabase, concurrently);
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(failed, "migration 1 (index concurrently): "));
    EXPECT_TRUE(ErrorHas(failed, "cannot run inside a transaction block"));
    EXPECT_TRUE(Applied().empty());
    EXPECT_FALSE(Exists("a"));
}

// TimescaleDB has such statements too. A compression policy can run in a
// transaction (EnableCompression's does).
TEST_F(MigrateTest, AContinuousAggregateWithDataFailsCleanly) {
    if (!CompressionAvailable()) {
        GTEST_SKIP() << "continuous aggregates need TimescaleDB's community "
                        "edition";
    }
    TestMigrations aggregate;
    aggregate.Add(1, "daily ticks",
                  "CREATE TABLE ticks (t TIMESTAMPTZ NOT NULL, v INT);\n"
                  "SELECT create_hypertable('ticks', 't');\n"
                  "CREATE MATERIALIZED VIEW ticks_daily\n"
                  "    WITH (timescaledb.continuous) AS\n"
                  "SELECT time_bucket('1 day', t) AS day, count(*)\n"
                  "FROM ticks GROUP BY 1;");
    auto failed = Migrate(*mDatabase, aggregate);
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(failed, "migration 1 (daily ticks): "));
    EXPECT_TRUE(ErrorHas(failed, "cannot run inside a transaction block"));
    EXPECT_TRUE(Applied().empty());
    EXPECT_FALSE(Exists("ticks"));
}

// A ROLLBACK in a migration's SQL drops what came before it and lets what
// follows commit on its own, so the migration must not be recorded as
// applied.
TEST_F(MigrateTest, AMigrationThatRollsBackItselfIsNotRecorded) {
    TestMigrations migrations;
    migrations.Add(1, "roll back",
                   "CREATE TABLE a (x INT);\nROLLBACK;\n"
                   "CREATE TABLE b (x INT);");
    auto failed = Migrate(*mDatabase, migrations);
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(
        failed, "migration 1 (roll back) ended its own transaction"));
    EXPECT_TRUE(Applied().empty());
    EXPECT_FALSE(Exists("a"));
    EXPECT_TRUE(Exists("b"));  // why the error says "partly applied"
}

// A COMMIT in a migration's SQL keeps what came before it when a later
// statement fails.
TEST_F(MigrateTest, AMigrationThatCommitsPartwayIsReported) {
    TestMigrations migrations;
    migrations.Add(1, "commit early",
                   "CREATE TABLE a (x INT);\nCOMMIT;\n"
                   "CREATE TABLE b (x INT);\nSELECT 1 / 0;");
    auto failed = Migrate(*mDatabase, migrations);
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(
        failed, "migration 1 (commit early) ended its own transaction"));
    EXPECT_TRUE(ErrorHas(failed, "division by zero"));
    EXPECT_TRUE(Applied().empty());
    EXPECT_TRUE(Exists("a"));  // committed before the failure
    EXPECT_FALSE(Exists("b"));
}

// A BEGIN with no COMMIT left the connection inside a transaction that
// never committed: the migration, its record and every later write on the
// connection were lost when it closed.
TEST_F(MigrateTest, AMigrationThatOnlyBeginsIsCommitted) {
    TestMigrations migrations;
    migrations.Add(1, "begin", "BEGIN;\nCREATE TABLE a (x INT);");
    ASSERT_OK(Migrate(*mDatabase, migrations));
    // Seen from another connection.
    EXPECT_EQ(Applied(), (std::vector<int>{1}));
    EXPECT_TRUE(Exists("a"));
    ASSERT_OK(mDatabase->Query("INSERT INTO a VALUES (7)"));
    auto rows = mAdmin->Query("SELECT x FROM " + mSchema + ".a");
    ASSERT_OK(rows);
    ASSERT_EQ(rows->size(), 1U);
    EXPECT_EQ(rows->front().front(), "7");
}

TEST_F(MigrateTest, AMissingPrivilegeFailsWithItsSqlState) {
    auto super = mAdmin->Query(
        "SELECT rolsuper FROM pg_roles WHERE rolname = current_user");
    ASSERT_OK(super);
    if (super->front().front() == "t") {
        GTEST_SKIP() << "a superuser has every privilege";
    }
    TestMigrations migrations;
    migrations.Add(1, "replica role",
                   "CREATE TABLE a (x INT);\n"
                   "SET LOCAL session_replication_role = replica;");
    auto failed = Migrate(*mDatabase, migrations);
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(failed, "migration 1 (replica role): "));
    EXPECT_TRUE(ErrorHas(failed, "permission denied"));
    EXPECT_EQ(failed.error().provider_code, "42501");
    EXPECT_TRUE(Applied().empty());
    EXPECT_FALSE(Exists("a"));
}

// Each statement has the connection's statement_timeout (5 minutes by
// default); a migration that needs longer sets its own.
TEST_F(MigrateTest, StatementTimeoutAppliesUnlessAMigrationSetsIt) {
    auto options = mOptions;
    options.statement_timeout = 200ms;
    auto database = ConnectScratch(options);
    ASSERT_TRUE(database);
    TestMigrations slow;
    slow.Add(1, "slow", "CREATE TABLE a (x INT);\nSELECT pg_sleep(1);");
    auto failed = Migrate(*database, slow);
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(failed, "migration 1 (slow): "));
    EXPECT_EQ(failed.error().provider_code, "57014");  // query_canceled
    EXPECT_TRUE(Applied().empty());
    EXPECT_FALSE(Exists("a"));

    TestMigrations patient;
    patient.Add(1, "slow",
                "SET LOCAL statement_timeout = '30s';\n"
                "CREATE TABLE a (x INT);\nSELECT pg_sleep(1);");
    ASSERT_OK(Migrate(*database, patient));
    EXPECT_EQ(Applied(), (std::vector<int>{1}));
}

TEST_F(MigrateTest, ALostConnectionLeavesNothingOfItsMigration) {
    TestMigrations migrations;
    migrations.Add(1, "create a", "CREATE TABLE a (x INT);")
        .Add(2, "create b",
             "CREATE TABLE b (x INT);\n"
             "SELECT pg_terminate_backend(pg_backend_pid());");
    auto failed = Migrate(*mDatabase, migrations);
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(failed, "migration 2 (create b): "));
    EXPECT_EQ(failed.error().category, types::ErrorCategory::kNetwork);
    EXPECT_EQ(Applied(), (std::vector<int>{1}));
    EXPECT_FALSE(Exists("b"));

    // The migration lock went with the session: a new one gets it at once
    // (a short timeout instead of waiting 5 minutes if not) and carries on.
    auto options = mOptions;
    options.statement_timeout = 5s;
    auto again = ConnectScratch(options);
    ASSERT_TRUE(again);
    TestMigrations fixed;
    fixed.Add(1, "create a", "CREATE TABLE a (x INT);")
        .Add(2, "create b", "CREATE TABLE b (x INT);");
    ASSERT_OK(Migrate(*again, fixed));
    EXPECT_EQ(Applied(), (std::vector<int>{1, 2}));
}

// A connection lost after the migrations, while turning on compression,
// fails Migrate instead of reconnecting: the new session would hold no
// migration lock and be back on the default search_path, where the next
// compression would run. The first compression's table name smuggles in a
// statement that ends the session.
TEST_F(MigrateTest, ALostConnectionIsNotReplacedWhileMigrating) {
    if (!CompressionAvailable()) {
        GTEST_SKIP() << "compression needs TimescaleDB's community edition";
    }
    TestMigrations migrations;
    migrations.Add(1, "create ticks",
                   "CREATE TABLE ticks (t TIMESTAMPTZ NOT NULL, v INT);\n"
                   "CREATE TABLE trades (t TIMESTAMPTZ NOT NULL, v INT);\n"
                   "SELECT create_hypertable('trades', 't');");
    const db::Compression compressions[] = {
        {"ticks ADD COLUMN w INT;\n"
         "SELECT pg_terminate_backend(pg_backend_pid());\n"
         "ALTER TABLE ticks",
         "v", "t", "2 days"},
        {"trades", "v", "t", "2 days"},
    };
    kestrel::testing::ErrorLines warnings(spdlog::level::warn);
    auto failed = Migrate(*mDatabase, migrations, compressions);
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error().category, types::ErrorCategory::kNetwork);
    EXPECT_TRUE(ErrorHas(failed, "connection lost while turning on "
                                 "compression"));
    EXPECT_EQ(warnings.Count("connection lost, reconnecting"), 0U);
    EXPECT_EQ(warnings.Count("cannot turn on compression for trades"), 1U);
    EXPECT_EQ(Applied(), (std::vector<int>{1}));
    // Not reconnected for the second compression, so not turned on.
    auto enabled = mAdmin->Query(
        "SELECT count(*) FROM timescaledb_information.hypertables "
        "WHERE hypertable_schema = $1 AND compression_enabled",
        {mSchema});
    ASSERT_OK(enabled);
    EXPECT_EQ(enabled->front().front(), "0");
    // Once Migrate has returned, the connection reconnects as before.
    ASSERT_OK(mDatabase->Query("SELECT 1"));
}

// Two processes starting together: the second waits for the first's lock,
// then finds the migrations applied. Without the lock it would create the
// same tables (no IF NOT EXISTS) and fail.
TEST_F(MigrateTest, ConcurrentRunsApplyEachMigrationOnce) {
    auto other = ConnectScratch(mOptions);
    ASSERT_TRUE(other);
    TestMigrations migrations;
    migrations
        .Add(1, "create a", "CREATE TABLE a (x INT);\nSELECT pg_sleep(0.5);")
        .Add(2, "create b", "CREATE TABLE b (x INT);");
    types::Result<void> first;
    types::Result<void> second;
    std::thread a([&] { first = Migrate(*mDatabase, migrations); });
    std::thread b([&] { second = Migrate(*other, migrations); });
    a.join();
    b.join();
    ASSERT_OK(first);
    ASSERT_OK(second);
    EXPECT_EQ(Applied(), (std::vector<int>{1, 2}));
}

TEST_F(MigrateTest, WaitsForTheMigrationLockUpToTheStatementTimeout) {
    ASSERT_OK(mAdmin->Query(std::string("SELECT pg_advisory_lock(") +
                            kMigrationLockKey + ")"));
    auto options = mOptions;
    options.statement_timeout = 300ms;
    auto database = ConnectScratch(options);
    ASSERT_TRUE(database);
    TestMigrations migrations;
    migrations.Add(1, "create a", "CREATE TABLE a (x INT);");
    auto failed = Migrate(*database, migrations);
    ASSERT_OK(mAdmin->Query(std::string("SELECT pg_advisory_unlock(") +
                            kMigrationLockKey + ")"));
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(failed, "waiting for the migration lock: "));
    EXPECT_EQ(failed.error().provider_code, "57014");
    EXPECT_TRUE(Applied().empty());

    ASSERT_OK(Migrate(*database, migrations));
    EXPECT_EQ(Applied(), (std::vector<int>{1}));
}

// A database another build migrated (a branch's migration, or this build's
// migrations renumbered) is refused before anything is applied, rather
// than skipping a migration or running one twice.
TEST_F(MigrateTest, RefusesADatabaseAnotherBuildMigrated) {
    TestMigrations theirs;
    theirs.Add(1, "create a", "CREATE TABLE a (x INT);")
        .Add(2, "create b", "CREATE TABLE b (x INT);");
    ASSERT_OK(Migrate(*mDatabase, theirs));

    TestMigrations renamed;
    renamed.Add(1, "create a", "CREATE TABLE a (x INT);")
        .Add(2, "create c", "CREATE TABLE c (x INT);")
        .Add(3, "create d", "CREATE TABLE d (x INT);");
    auto failed = Migrate(*mDatabase, renamed);
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(failed,
                         "schema_migrations records migration 2 as \"create "
                         "b\", but this build's migration 2 is \"create "
                         "c\""));

    TestMigrations skipped;
    skipped.Add(1, "create a", "CREATE TABLE a (x INT);")
        .Add(3, "create d", "CREATE TABLE d (x INT);");
    failed = Migrate(*mDatabase, skipped);
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(failed,
                         "schema_migrations records migration 2 (create b), "
                         "which this build does not have"));

    ASSERT_OK(mAdmin->Query("DELETE FROM " + mSchema +
                            ".schema_migrations WHERE version = 1"));
    TestMigrations ours;
    ours.Add(1, "create a", "CREATE TABLE a (x INT);")
        .Add(2, "create b", "CREATE TABLE b (x INT);")
        .Add(3, "create d", "CREATE TABLE d (x INT);");
    failed = Migrate(*mDatabase, ours);
    ASSERT_FALSE(failed);
    EXPECT_TRUE(ErrorHas(failed,
                         "migration 1 (create a) is not applied, but the "
                         "later migration 2 is"));

    EXPECT_EQ(Applied(), (std::vector<int>{2}));
    EXPECT_FALSE(Exists("c"));
    EXPECT_FALSE(Exists("d"));
}

// An older build after a rollback: it runs, with a warning.
TEST_F(MigrateTest, WarnsAboutADatabaseANewerBuildMigrated) {
    TestMigrations newer;
    newer.Add(1, "create a", "CREATE TABLE a (x INT);")
        .Add(2, "create b", "CREATE TABLE b (x INT);");
    ASSERT_OK(Migrate(*mDatabase, newer));

    TestMigrations older;
    older.Add(1, "create a", "CREATE TABLE a (x INT);");
    kestrel::testing::ErrorLines warnings(spdlog::level::warn);
    ASSERT_OK(Migrate(*mDatabase, older));
    EXPECT_EQ(warnings.Count("schema_migrations records migration 2 (create "
                             "b), newer than this build's newest (1)"),
              1U);
    EXPECT_EQ(Applied(), (std::vector<int>{1, 2}));
}

TEST_F(MigrateTest, RefusesAMalformedMigrationList) {
    TestMigrations out_of_order;
    out_of_order.Add(2, "create b", "CREATE TABLE b (x INT);")
        .Add(1, "create a", "CREATE TABLE a (x INT);");
    TestMigrations repeated;
    repeated.Add(1, "create a", "CREATE TABLE a (x INT);")
        .Add(1, "create b", "CREATE TABLE b (x INT);");
    TestMigrations zero;
    zero.Add(0, "create a", "CREATE TABLE a (x INT);");
    TestMigrations unnamed;
    unnamed.Add(1, "", "CREATE TABLE a (x INT);");
    for (const auto* list : {&out_of_order, &repeated, &zero, &unnamed}) {
        auto failed = Migrate(*mDatabase, *list);
        ASSERT_FALSE(failed);
        EXPECT_EQ(failed.error().category, types::ErrorCategory::kInternal);
        EXPECT_TRUE(ErrorHas(failed, "migrations: version "));
    }
    const db::Migration blank_sql[] = {{1, "empty", " \t\n"}};
    auto no_sql = db::Migrate(*mDatabase, blank_sql);
    ASSERT_FALSE(no_sql);
    EXPECT_EQ(no_sql.error().category, types::ErrorCategory::kInternal);
    EXPECT_TRUE(ErrorHas(no_sql, "has no name or no SQL"));

    TestMigrations valid;
    valid.Add(1, "create a", "CREATE TABLE a (x INT);");
    const db::Compression bad_compression[] = {{"a", "", "x", "2 days"}};
    auto bad_comp = Migrate(*mDatabase, valid, bad_compression);
    ASSERT_FALSE(bad_comp);
    EXPECT_EQ(bad_comp.error().category, types::ErrorCategory::kInternal);
    EXPECT_TRUE(ErrorHas(bad_comp, "compressions: entry 0"));

    // Refused before touching the database.
    EXPECT_FALSE(Exists("schema_migrations"));
}

// Two threads sharing one Database cannot re-enter the session advisory lock
// and clear mMigrating early.
TEST_F(MigrateTest, RefusesConcurrentMigrateOnOneDatabase) {
    TestMigrations migrations;
    migrations.Add(1, "create a", "CREATE TABLE a (x INT);");
    {
        auto held = db::MigrationRunner::ScopedLock::Acquire(*mDatabase);
        ASSERT_OK(held);
        types::Result<void> second;
        std::thread waiter(
            [&] { second = Migrate(*mDatabase, migrations); });
        waiter.join();
        ASSERT_FALSE(second);
        EXPECT_EQ(second.error().category, types::ErrorCategory::kInternal);
        EXPECT_TRUE(ErrorHas(second, "already running on this connection"));
        EXPECT_FALSE(Exists("schema_migrations"));
    }
    ASSERT_OK(Migrate(*mDatabase, migrations));
    EXPECT_EQ(Applied(), (std::vector<int>{1}));
}

// An exception unwinding out of Migrate rolls back any open or aborted
// transaction before releasing the session advisory lock.
TEST_F(MigrateTest, UnlocksAndRollsBackOnExceptionUnwind) {
    kestrel::testing::ErrorLines warnings(spdlog::level::warn);
    const auto lock_is_free = [&] {
        auto got = mAdmin->Query(std::string("SELECT pg_try_advisory_lock(") +
                                 kMigrationLockKey + ")");
        if (!got || got->empty() || got->front().front() != "t") {
            return false;
        }
        auto rel = mAdmin->Query(std::string("SELECT pg_advisory_unlock(") +
                                 kMigrationLockKey + ")");
        EXPECT_TRUE(rel.has_value());
        return true;
    };

    bool caught = false;
    try {
        auto held = db::MigrationRunner::ScopedLock::Acquire(*mDatabase);
        ASSERT_OK(held);
        ASSERT_OK(mDatabase->Query("BEGIN"));
        ASSERT_OK(
            mDatabase->Query("CREATE TABLE " + mSchema + ".a (x INT)"));
        throw std::runtime_error("unwind active transaction");
    } catch (const std::runtime_error&) {
        caught = true;
    }
    EXPECT_TRUE(caught);
    EXPECT_FALSE(Exists("a"));
    EXPECT_TRUE(lock_is_free());
    ASSERT_OK(mDatabase->Query("SELECT 1"));

    caught = false;
    try {
        auto held = db::MigrationRunner::ScopedLock::Acquire(*mDatabase);
        ASSERT_OK(held);
        ASSERT_OK(mDatabase->Query("BEGIN"));
        EXPECT_FALSE(mDatabase->Query("SELECT 1 / 0"));
        throw std::runtime_error("unwind aborted transaction");
    } catch (const std::runtime_error&) {
        caught = true;
    }
    EXPECT_TRUE(caught);
    EXPECT_TRUE(lock_is_free());
    EXPECT_EQ(warnings.Count("cannot release the migration lock"), 0U);
    ASSERT_OK(mDatabase->Query("SELECT 1"));
}

// Compression is logged, not returned: the tables work uncompressed.
TEST_F(MigrateTest, ACompressionFailureLeavesTheMigrationsApplied) {
    if (!CompressionAvailable()) {
        GTEST_SKIP() << "compression needs TimescaleDB's community edition";
    }
    TestMigrations migrations;
    migrations.Add(1, "create ticks",
                   "CREATE TABLE ticks (t TIMESTAMPTZ NOT NULL, v INT);\n"
                   "SELECT create_hypertable('ticks', 't');\n"
                   "CREATE TABLE trades (t TIMESTAMPTZ NOT NULL, v INT);\n"
                   "SELECT create_hypertable('trades', 't');");
    const db::Compression compressions[] = {
        {"ticks", "no_such_column", "t", "2 days"},
        {"trades", "v", "t", "2 days"},
    };
    kestrel::testing::ErrorLines warnings(spdlog::level::warn);
    ASSERT_OK(Migrate(*mDatabase, migrations, compressions));
    EXPECT_EQ(warnings.Count("cannot turn on compression for ticks"), 1U);
    EXPECT_EQ(Applied(), (std::vector<int>{1}));
    auto enabled = mAdmin->Query(
        "SELECT hypertable_name FROM timescaledb_information.hypertables "
        "WHERE hypertable_schema = $1 AND compression_enabled",
        {mSchema});
    ASSERT_OK(enabled);
    ASSERT_EQ(enabled->size(), 1U);
    EXPECT_EQ(enabled->front().front(), "trades");
}

}  // namespace
