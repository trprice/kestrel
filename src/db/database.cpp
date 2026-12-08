#include "kestrel/db/database.hpp"

#include <libpq-fe.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <span>
#include <string_view>

#include "migrations.hpp"
#include "sql_rows.hpp"

namespace kestrel::db {

using types::ErrorCategory;
using types::MakeError;
using types::Result;

namespace {

// Arbitrary application-wide key (7452135901) serialising concurrent
// migrators. Kept as string literals so UnlockMigrations needs no allocation.
constexpr const char* kLockMigrationsSql =
    "SELECT pg_advisory_lock(7452135901)";
constexpr const char* kUnlockMigrationsSql =
    "SELECT pg_advisory_unlock(7452135901)";

struct ResultDeleter {
    void operator()(PGresult* r) const { PQclear(r); }
};
using ResultPtr = std::unique_ptr<PGresult, ResultDeleter>;

types::Error ConnectionError(const PGconn* conn, std::string_view what) {
    std::string message(PQerrorMessage(conn));
    while (!message.empty() &&
           (message.back() == '\n' || message.back() == '\r')) {
        message.pop_back();
    }
    return MakeError(ErrorCategory::kNetwork,
                     std::string(what) + ": " + message)
        .error();
}

// Maps a failed statement to an error category by SQLSTATE class.
types::Error StatementError(const PGresult* res, const PGconn* conn) {
    const char* state = PQresultErrorField(res, PG_DIAG_SQLSTATE);
    std::string message(PQresultErrorMessage(res));
    while (!message.empty() &&
           (message.back() == '\n' || message.back() == '\r')) {
        message.pop_back();
    }
    if (!state) {
        // No SQLSTATE: the server was never reached (connection lost, OOM).
        return ConnectionError(conn, "database");
    }
    ErrorCategory category = ErrorCategory::kRejected;
    const std::string_view code(state);
    if (code.starts_with("08") || code.starts_with("57P") ||
        code.starts_with("53")) {
        category =
            ErrorCategory::kNetwork;  // connection / shutdown / resources
    } else if (code.starts_with("28")) {
        category = ErrorCategory::kAuth;
    } else if (code.starts_with("40")) {
        category = ErrorCategory::kServer;  // serialization / deadlock
    }
    auto err = MakeError(category, "database: " + message, std::nullopt,
                         std::string(code))
                   .error();
    return err;
}

PGconn* Open(const ConnectionOptions& o) {
    std::vector<const char*> keys;
    std::vector<const char*> values;
    std::deque<std::string> storage;  // keeps every value alive for the call
    auto add = [&](const char* key, std::string value) {
        if (!value.empty()) {
            keys.push_back(key);
            values.push_back(storage.emplace_back(std::move(value)).c_str());
        }
    };
    add("host", o.host);
    if (o.port) {
        add("port", std::to_string(*o.port));
    }
    add("dbname", o.dbname);
    add("user", o.user);
    add("password", o.password);
    add("sslmode", o.sslmode);
    add("application_name", "kestrel");
    // A server or network that stops answering must not hang the caller (a
    // stream thread recording bars, say): give up connecting after 10 s,
    // notice a dead peer with keepalives (idle 30 s, then every 10 s, 3
    // tries), and drop a connection whose sent data goes unacknowledged
    // for 60 s.
    add("connect_timeout", "10");
    add("keepalives", "1");
    add("keepalives_idle", "30");
    add("keepalives_interval", "10");
    add("keepalives_count", "3");
    add("tcp_user_timeout", "60000");
    add("options", "-c client_min_messages=warning -c statement_timeout=" +
                       std::to_string(o.statement_timeout.count()));
    keys.push_back(nullptr);
    values.push_back(nullptr);
    return PQconnectdbParams(keys.data(), values.data(), 0);
}

}  // namespace

Database::Database(ConnectionOptions options, PGconn* conn)
    : mOptions(std::move(options)), mConn(conn) {}

Database::~Database() {
    if (mConn) {
        PQfinish(mConn);
    }
}

std::optional<std::string> LowDiskMessage(const std::string& path,
                                          std::uintmax_t available,
                                          std::uintmax_t capacity) {
    constexpr std::uintmax_t kGb = 1'000'000'000;
    if (capacity == 0 || (available >= 5 * kGb && available * 10 >= capacity)) {
        return std::nullopt;
    }
    const auto tenths = [](std::uintmax_t bytes) {
        return std::format("{}.{}", bytes / kGb, bytes % kGb / (kGb / 10));
    };
    return std::format(
        "database disk nearly full: {} GB free of {} GB ({}%) at {}",
        tenths(available), tenths(capacity), available * 100 / capacity, path);
}

Result<std::unique_ptr<Database>> Database::Connect(
    const ConnectionOptions& options) {
    PGconn* conn = Open(options);
    if (!conn) {
        return MakeError(ErrorCategory::kInternal,
                         "database: could not allocate a connection");
    }
    if (PQstatus(conn) != CONNECTION_OK) {
        auto err = ConnectionError(conn, "database connect");
        PQfinish(conn);
        return std::unexpected(std::move(err));
    }
    return std::unique_ptr<Database>(new Database(options, conn));
}

Result<void> Database::EnsureConnected() {
    if (PQstatus(mConn) == CONNECTION_OK) {
        return {};
    }
    if (mMigrating) {
        // A new session would not hold the migration lock, nor any session
        // setting the migration relies on (its search_path, say).
        return std::unexpected(ConnectionError(
            mConn,
            "database: connection lost while migrating, and the migration "
            "lock with it; not reconnecting until Migrate returns"));
    }
    if (mInTransaction) {
        // A new session would run later statements in autocommit mode outside
        // the rolled-back transaction.
        return std::unexpected(ConnectionError(
            mConn,
            "database: connection lost during a transaction; not reconnecting "
            "until the transaction ends"));
    }
    spdlog::warn("database: connection lost, reconnecting");
    PQfinish(mConn);
    mConn = Open(mOptions);
    if (!mConn) {
        return MakeError(ErrorCategory::kInternal,
                         "database: could not allocate a connection");
    }
    if (PQstatus(mConn) != CONNECTION_OK) {
        return std::unexpected(ConnectionError(mConn, "database reconnect"));
    }
    return {};
}

Result<std::vector<Database::Row>> Database::Query(
    const std::string& sql,
    const std::vector<std::optional<std::string>>& params) {
    std::lock_guard lock(mMutex);
    if (auto ok = EnsureConnected(); !ok) {
        return std::unexpected(ok.error());
    }
    return QueryLocked(sql, params);
}

Database::Transaction::~Transaction() noexcept {
    if (mDatabase != nullptr) {
        mDatabase->RollbackTransaction();
    }
}

Result<void> Database::Transaction::Commit() {
    if (mDatabase == nullptr) {
        return MakeError(ErrorCategory::kInternal,
                         "database: transaction has already ended");
    }
    return std::exchange(mDatabase, nullptr)->CommitTransaction();
}

Result<Database::Transaction> Database::BeginTransaction() {
    std::lock_guard lock(mMutex);
    if (mInTransaction) {
        return MakeError(
            ErrorCategory::kInternal,
            "database: a transaction is already open on this connection");
    }
    if (mMigrating) {
        return MakeError(
            ErrorCategory::kInternal,
            "database: cannot begin a transaction while Migrate is running");
    }
    if (auto ok = EnsureConnected(); !ok) {
        return std::unexpected(ok.error());
    }
    if (PQtransactionStatus(mConn) != PQTRANS_IDLE) {
        return MakeError(
            ErrorCategory::kInternal,
            "database: connection already has an active transaction");
    }
    if (auto ok = ExecLocked("BEGIN"); !ok) {
        return std::unexpected(ok.error());
    }
    if (PQstatus(mConn) != CONNECTION_OK ||
        PQtransactionStatus(mConn) != PQTRANS_INTRANS) {
        if (PQstatus(mConn) == CONNECTION_OK) {
            if (const auto state = PQtransactionStatus(mConn);
                state == PQTRANS_INTRANS || state == PQTRANS_INERROR) {
                PQclear(PQexec(mConn, "ROLLBACK"));
            }
        }
        return std::unexpected(
            ConnectionError(mConn, "database begin transaction"));
    }
    mInTransaction = true;
    return Transaction(this);
}

Result<void> Database::CommitTransaction() {
    std::lock_guard lock(mMutex);
    if (!mInTransaction) {
        return MakeError(ErrorCategory::kInternal,
                         "database: no transaction is open");
    }
    mInTransaction = false;
    if (PQstatus(mConn) != CONNECTION_OK) {
        return std::unexpected(ConnectionError(
            mConn, "database: connection lost during transaction"));
    }
    const auto state = PQtransactionStatus(mConn);
    if (state == PQTRANS_INERROR) {
        PQclear(PQexec(mConn, "ROLLBACK"));
        return MakeError(ErrorCategory::kInternal,
                         "database: cannot commit an aborted transaction");
    }
    if (state != PQTRANS_INTRANS) {
        return MakeError(ErrorCategory::kInternal,
                         "database: transaction ended before Commit");
    }
    ResultPtr res(PQexec(mConn, "COMMIT"));
    if (!res) {
        return std::unexpected(ConnectionError(mConn, "database commit"));
    }
    if (PQresultStatus(res.get()) != PGRES_COMMAND_OK) {
        auto err = StatementError(res.get(), mConn);
        if (PQstatus(mConn) == CONNECTION_OK) {
            if (const auto after = PQtransactionStatus(mConn);
                after == PQTRANS_INTRANS || after == PQTRANS_INERROR) {
                PQclear(PQexec(mConn, "ROLLBACK"));
            }
        }
        return std::unexpected(std::move(err));
    }
    const char* tag = PQcmdStatus(res.get());
    if (tag == nullptr || std::string_view(tag) != "COMMIT") {
        return MakeError(
            ErrorCategory::kInternal,
            "database: COMMIT rolled back an aborted transaction");
    }
    return {};
}

void Database::RollbackTransaction() noexcept {
    try {
        std::lock_guard lock(mMutex);
        mInTransaction = false;
        if (PQstatus(mConn) != CONNECTION_OK) {
            return;
        }
        if (const auto state = PQtransactionStatus(mConn);
            state == PQTRANS_INTRANS || state == PQTRANS_INERROR) {
            ResultPtr res(PQexec(mConn, "ROLLBACK"));
            if (!res || PQresultStatus(res.get()) != PGRES_COMMAND_OK) {
                const auto err =
                    res ? StatementError(res.get(), mConn)
                        : ConnectionError(mConn, "database rollback");
                spdlog::debug("database: rollback failed: {}", err.ToString());
            }
        }
    } catch (...) {
        std::fputs("database: failed to roll back transaction\n", stderr);
    }
}

Result<std::vector<Database::Row>> Database::QueryLocked(
    const std::string& sql,
    const std::vector<std::optional<std::string>>& params) {
    std::vector<const char*> values;
    values.reserve(params.size());
    for (const auto& p : params) {
        values.push_back(p ? p->c_str() : nullptr);
    }
    // Not sent again after a failure: the server may have run it before the
    // connection dropped (an INSERT would be made twice). EnsureConnected
    // above reconnects for the next call.
    ResultPtr res(PQexecParams(mConn, sql.c_str(),
                               static_cast<int>(params.size()), nullptr,
                               values.data(), nullptr, nullptr, 0));
    if (!res) {
        return std::unexpected(ConnectionError(mConn, "database query"));
    }
    const auto status = PQresultStatus(res.get());
    if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK) {
        return std::unexpected(StatementError(res.get(), mConn));
    }
    std::vector<Row> rows;
    const int n_rows = PQntuples(res.get());
    const int n_cols = PQnfields(res.get());
    rows.reserve(static_cast<std::size_t>(n_rows));
    for (int r = 0; r < n_rows; ++r) {
        Row row;
        row.reserve(static_cast<std::size_t>(n_cols));
        for (int c = 0; c < n_cols; ++c) {
            if (PQgetisnull(res.get(), r, c)) {
                row.emplace_back(std::nullopt);
            } else {
                row.emplace_back(PQgetvalue(res.get(), r, c));
            }
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

Result<void> Database::ExecScript(const std::string& sql) {
    std::lock_guard lock(mMutex);
    if (auto ok = EnsureConnected(); !ok) {
        return std::unexpected(ok.error());
    }
    // One simple-protocol string with several statements runs in a single
    // implicit transaction, so a failed script leaves nothing behind.
    return ExecLocked(sql);
}

Result<void> Database::ExecLocked(const std::string& sql) {
    ResultPtr res(PQexec(mConn, sql.c_str()));
    if (!res) {
        return std::unexpected(ConnectionError(mConn, "database script"));
    }
    if (PQresultStatus(res.get()) != PGRES_COMMAND_OK &&
        PQresultStatus(res.get()) != PGRES_TUPLES_OK) {
        return std::unexpected(StatementError(res.get(), mConn));
    }
    return {};
}

namespace {

std::string MigrationLabel(const Migration& m) {
    return std::format("migration {} ({})", m.version, m.name);
}

types::Error MigrationError(const Migration& m, types::Error err) {
    err.message = MigrationLabel(m) + ": " + err.message;
    return err;
}

bool IsBlank(const char* s) {
    if (s == nullptr) {
        return true;
    }
    for (; *s != '\0'; ++s) {
        if (!std::isspace(static_cast<unsigned char>(*s))) {
            return false;
        }
    }
    return true;
}

// What schema_migrations records must be this build's migrations, by
// version and name, with none of this build's missing below the newest
// recorded. Otherwise another build (a branch, or one whose migrations were
// renumbered) migrated the database, and applying this build's on top could
// skip a migration or apply one twice. Versions above this build's newest
// are a newer build's, checked by the caller.
Result<void> CheckApplied(std::span<const Migration> migrations,
                          const std::map<std::int64_t, std::string>& applied) {
    constexpr const char* kAdvice =
        "; another build migrated this database: compare schema_migrations "
        "with src/db/migrations.cpp";
    const std::int64_t newest_known =
        migrations.empty() ? 0 : migrations.back().version;
    for (const auto& [version, name] : applied) {
        if (version > newest_known) {
            break;
        }
        const auto it =
            std::ranges::find(migrations, version, &Migration::version);
        if (it == migrations.end()) {
            return MakeError(
                ErrorCategory::kInternal,
                std::format("schema_migrations records migration {} ({}), "
                            "which this build does not have{}",
                            version, name, kAdvice));
        }
        if (name != it->name) {
            return MakeError(
                ErrorCategory::kInternal,
                std::format("schema_migrations records migration {} as "
                            "\"{}\", but this build's migration {} is "
                            "\"{}\"{}",
                            version, name, version, it->name, kAdvice));
        }
    }
    const std::int64_t newest_applied =
        applied.empty() ? 0 : applied.rbegin()->first;
    for (const auto& m : migrations) {
        if (m.version < newest_applied && !applied.contains(m.version)) {
            return MakeError(
                ErrorCategory::kInternal,
                std::format("{} is not applied, but the later migration {} "
                            "is{}",
                            MigrationLabel(m), newest_applied, kAdvice));
        }
    }
    return {};
}

}  // namespace

// Versions must be positive and strictly increasing, so that the list's
// order is the order schema_migrations records them in.
Result<void> CheckMigrationList(std::span<const Migration> migrations) {
    int previous = 0;
    for (const auto& m : migrations) {
        if (m.version <= previous) {
            return MakeError(
                ErrorCategory::kInternal,
                std::format("migrations: version {} after {}: versions must "
                            "be positive and strictly increasing",
                            m.version, previous));
        }
        if (IsBlank(m.name) || IsBlank(m.sql)) {
            return MakeError(
                ErrorCategory::kInternal,
                std::format("migrations: version {} has no name or no SQL",
                            m.version));
        }
        previous = m.version;
    }
    return {};
}

Result<void> CheckCompressionList(std::span<const Compression> compressions) {
    for (std::size_t i = 0; i < compressions.size(); ++i) {
        const auto& c = compressions[i];
        if (IsBlank(c.table) || IsBlank(c.segment_by) || IsBlank(c.order_by) ||
            IsBlank(c.compress_after)) {
            return MakeError(
                ErrorCategory::kInternal,
                std::format("compressions: entry {} has an empty table, "
                            "segment_by, order_by or compress_after",
                            i));
        }
    }
    return {};
}

Result<void> Database::Migrate() {
    const auto& migrations = Migrations();
    const auto& compressions = Compressions();
    return Migrate(migrations.data(), migrations.size(), compressions.data(),
                   compressions.size());
}

Result<void> Database::Migrate(const Migration* migration_ptr,
                               std::size_t migration_count,
                               const Compression* compression_ptr,
                               std::size_t compression_count) {
    const std::span<const Migration> migrations(migration_ptr,
                                                migration_count);
    const std::span<const Compression> compressions(compression_ptr,
                                                    compression_count);
    if (auto valid = CheckMigrationList(migrations); !valid) {
        return valid;
    }
    if (auto valid = CheckCompressionList(compressions); !valid) {
        return valid;
    }
    auto locked = MigrationRunner::ScopedLock::Acquire(*this);
    if (!locked) {
        return std::unexpected(locked.error());
    }

    // CREATE EXTENSION needs a superuser the first time for timescaledb, so
    // only attempt it when the extension is missing.
    auto ext =
        Query("SELECT 1 FROM pg_extension WHERE extname = 'timescaledb'");
    if (!ext) {
        return std::unexpected(ext.error());
    }
    if (ext->empty()) {
        if (auto ok = ExecScript("CREATE EXTENSION IF NOT EXISTS timescaledb");
            !ok) {
            auto err = ok.error();
            err.message +=
                " (a superuser must run CREATE EXTENSION timescaledb in this "
                "database once)";
            return std::unexpected(std::move(err));
        }
    }
    if (auto ok = ExecScript("CREATE TABLE IF NOT EXISTS schema_migrations ("
                             "version INTEGER PRIMARY KEY, name TEXT NOT NULL, "
                             "applied_at TIMESTAMPTZ NOT NULL DEFAULT now())");
        !ok) {
        return std::unexpected(ok.error());
    }
    auto rows = Query("SELECT version, name FROM schema_migrations");
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::map<std::int64_t, std::string> applied;
    for (const auto& row : *rows) {
        if (row.size() != 2 || !row[1]) {
            return std::unexpected(types::Error{ErrorCategory::kParse,
                                     "schema_migrations: unexpected row",
                                     std::nullopt, std::nullopt,
                                     std::nullopt});
        }
        const auto version =
            sql::ParseInt(row[0], "schema_migrations: version");
        if (!version) {
            return std::unexpected(version.error());
        }
        applied.emplace(*version, *row[1]);
    }
    if (auto ok = CheckApplied(migrations, applied); !ok) {
        return std::unexpected(ok.error());
    }
    const int newest_known = migrations.empty() ? 0 : migrations.back().version;
    if (!applied.empty() && applied.rbegin()->first > newest_known) {
        // Not refused: a newer build's migrations add to the schema, and
        // refusing would stop an older build from running after a rollback.
        spdlog::warn(
            "database: schema_migrations records migration {} ({}), newer "
            "than this build's newest ({}): a newer build migrated this "
            "database, and this build may not match its schema",
            applied.rbegin()->first, applied.rbegin()->second, newest_known);
    }

    for (const auto& m : migrations) {
        if (applied.contains(m.version)) {
            continue;
        }
        spdlog::info("database: applying migration {} ({})", m.version, m.name);
        if (auto ok = ApplyMigration(m); !ok) {
            return std::unexpected(ok.error());
        }
    }
    EnableCompression(compressions.data(), compressions.size());
    // Compression failures are only logged, but not a lost connection: the
    // caller's next query would run on a new session.
    std::optional<types::Error> lost;
    {
        std::lock_guard lock(mMutex);
        if (PQstatus(mConn) != CONNECTION_OK) {
            lost = ConnectionError(mConn,
                                   "database: connection lost while turning "
                                   "on compression");
        }
    }
    if (lost) {
        return std::unexpected(std::move(*lost));
    }
    return {};
}

Result<void> Database::LockMigrations() {
    std::lock_guard lock(mMutex);
    if (mMigrating) {
        return MakeError(
            ErrorCategory::kInternal,
            "database: Migrate is already running on this connection");
    }
    if (mInTransaction) {
        return MakeError(
            ErrorCategory::kInternal,
            "database: cannot run Migrate inside an open transaction");
    }
    if (auto ok = EnsureConnected(); !ok) {
        return ok;
    }
    // Session-level advisory lock: held on this connection until released or
    // until the connection closes. A second process waits here (up to the
    // statement timeout), then finds the migrations applied.
    auto locked = QueryLocked(kLockMigrationsSql, {});
    if (!locked) {
        auto err = locked.error();
        err.message = "waiting for the migration lock: " + err.message;
        return std::unexpected(std::move(err));
    }
    // Taken in the same hold of mMutex as the lock, so no other thread can
    // replace the connection in between.
    mMigrating = true;
    return {};
}

Result<void> Database::ApplyMigration(const Migration& m) {
    std::lock_guard lock(mMutex);
    // Fails rather than reconnects while migrating.
    if (auto ok = EnsureConnected(); !ok) {
        return std::unexpected(MigrationError(m, ok.error()));
    }
    // An explicit transaction rather than a several-statement string's
    // implicit one, so the session's transaction state shows afterwards
    // whether the SQL ended the transaction itself. A COMMIT or ROLLBACK in
    // the middle of a migration commits part of it, which no rollback here
    // can undo; recording it as applied would hide that.
    // A failed ROLLBACK means the connection is gone, and the transaction
    // with it.
    const auto roll_back = [this] {
        if (auto rolled = ExecLocked("ROLLBACK"); !rolled) {
            spdlog::debug("database: rollback failed: {}",
                          rolled.error().ToString());
        }
    };
    auto ran = ExecLocked(std::string("BEGIN;\n") + m.sql);
    const auto state = PQtransactionStatus(mConn);
    if (state == PQTRANS_IDLE) {
        std::string message =
            MigrationLabel(m) +
            " ended its own transaction (a COMMIT, ROLLBACK or END in its "
            "SQL), so it may be partly applied, and it is not recorded as "
            "applied; take the transaction control out and check the "
            "schema by hand";
        if (!ran) {
            message += ": " + ran.error().message;
        }
        return MakeError(ErrorCategory::kInternal, std::move(message));
    }
    if (!ran) {
        if (state == PQTRANS_INTRANS || state == PQTRANS_INERROR) {
            roll_back();
        }
        return std::unexpected(MigrationError(m, ran.error()));
    }
    std::unique_ptr<char, void (*)(void*)> name(
        PQescapeLiteral(mConn, m.name, std::strlen(m.name)), PQfreemem);
    if (!name) {
        auto err = ConnectionError(mConn, "database");
        if (const auto tx = PQtransactionStatus(mConn);
            tx == PQTRANS_INTRANS || tx == PQTRANS_INERROR) {
            roll_back();
        }
        return std::unexpected(MigrationError(m, std::move(err)));
    }
    auto recorded = ExecLocked(
        std::format("INSERT INTO schema_migrations (version, name) "
                    "VALUES ({}, {});\nCOMMIT;",
                    m.version, name.get()));
    if (!recorded) {
        // A failed INSERT leaves the transaction open and aborted; a failed
        // COMMIT has already rolled it back.
        if (const auto tx = PQtransactionStatus(mConn);
            tx == PQTRANS_INTRANS || tx == PQTRANS_INERROR) {
            roll_back();
        }
        return std::unexpected(MigrationError(m, recorded.error()));
    }
    return {};
}

void Database::UnlockMigrations() noexcept {
    try {
        std::lock_guard lock(mMutex);
        mMigrating = false;
        // A lost connection took the lock with its session; a new session
        // would have nothing to release.
        if (PQstatus(mConn) != CONNECTION_OK) {
            return;
        }
        // An exception unwinding out of ApplyMigration can leave an open or
        // aborted transaction on mConn; roll it back before unlocking so
        // pg_advisory_unlock neither runs inside it nor fails on an aborted
        // transaction.
        if (const auto state = PQtransactionStatus(mConn);
            state == PQTRANS_INTRANS || state == PQTRANS_INERROR) {
            PQclear(PQexec(mConn, "ROLLBACK"));
            if (PQstatus(mConn) != CONNECTION_OK) {
                return;
            }
        }
        ResultPtr res(PQexec(mConn, kUnlockMigrationsSql));
        if (!res || (PQresultStatus(res.get()) != PGRES_COMMAND_OK &&
                     PQresultStatus(res.get()) != PGRES_TUPLES_OK)) {
            const auto err = res ? StatementError(res.get(), mConn)
                                 : ConnectionError(mConn, "database script");
            spdlog::warn(
                "database: cannot release the migration lock, held until the "
                "connection closes: {}",
                err.ToString());
        }
    } catch (...) {
        // Never let a destructor-triggered unlock terminate during unwind.
        std::fputs("database: failed to release migration lock\n", stderr);
    }
}

namespace {

// DML (inserts with ON CONFLICT and upserts) on compressed chunks requires
// TimescaleDB 2.11+.
bool CompressionSupportedVersion(std::string_view v) {
    const auto dot = v.find('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    int major = 0;
    int minor = 0;
    const auto [p1, e1] = std::from_chars(v.data(), v.data() + dot, major);
    if (e1 != std::errc{} || p1 != v.data() + dot) {
        return false;
    }
    const auto rest = v.substr(dot + 1);
    const auto end =
        std::min(rest.find_first_not_of("0123456789"), rest.size());
    const auto [p2, e2] =
        std::from_chars(rest.data(), rest.data() + end, minor);
    if (e2 != std::errc{} || end == 0 || p2 != rest.data() + end) {
        return false;
    }
    return major > 2 || (major == 2 && minor >= 11);
}

}  // namespace

void Database::EnableCompression(const Compression* compression_ptr,
                                 std::size_t compression_count) {
    const std::span<const Compression> compressions(compression_ptr,
                                                    compression_count);
    if (compressions.empty()) {
        return;
    }
    // Compression is in TimescaleDB's community edition (license
    // "timescale"); the Apache-only build has none.
    auto license = Query("SELECT current_setting('timescaledb.license', true)");
    if (!license) {
        spdlog::warn(
            "database: cannot read the TimescaleDB license: {}; "
            "compression not checked",
            license.error().ToString());
        return;
    }
    if (license->empty() || license->front().empty() ||
        license->front().front() != "timescale") {
        spdlog::debug(
            "database: TimescaleDB's Apache build has no "
            "compression; the hypertables stay uncompressed");
        return;
    }
    auto ext_ver = Query(
        "SELECT extversion FROM pg_extension WHERE extname = "
        "'timescaledb'");
    if (!ext_ver || ext_ver->empty() || ext_ver->front().empty() ||
        !ext_ver->front().front()) {
        spdlog::warn(
            "database: cannot read the TimescaleDB version; compression not "
            "checked");
        return;
    }
    if (!CompressionSupportedVersion(*ext_ver->front().front())) {
        spdlog::warn(
            "database: TimescaleDB {} is older than 2.11 (needed for upserts "
            "into compressed chunks); the hypertables stay uncompressed",
            *ext_ver->front().front());
        return;
    }
    auto enabled = Query(
        "SELECT hypertable_name FROM timescaledb_information.hypertables "
        "WHERE hypertable_schema = current_schema() AND "
        "compression_enabled");
    if (!enabled) {
        spdlog::warn(
            "database: cannot read which hypertables are "
            "compressed: {}",
            enabled.error().ToString());
        return;
    }
    for (const auto& c : compressions) {
        const bool on = std::ranges::any_of(*enabled, [&](const Row& row) {
            return !row.empty() && row.front() == c.table;
        });
        if (on) {
            continue;
        }
        // Constants from migrations.cpp, not input. Bound the lock wait so a
        // startup never blocks writers behind a long backtest read.
        const std::string table = c.table;
        const std::string script =
            "SET LOCAL lock_timeout = '5s';\nALTER TABLE " + table +
            " SET (timescaledb.compress, timescaledb.compress_segmentby = '" +
            c.segment_by + "', timescaledb.compress_orderby = '" + c.order_by +
            "');\nSELECT add_compression_policy('" + table + "', INTERVAL '" +
            c.compress_after + "', if_not_exists => true);";
        if (auto ok = ExecScript(script); !ok) {
            spdlog::warn("database: cannot turn on compression for {}: {}",
                         table, ok.error().ToString());
            continue;
        }
        spdlog::info("database: compressing {} chunks older than {}", table,
                     c.compress_after);
    }
}

}  // namespace kestrel::db
