#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "kestrel/types/error.hpp"

struct pg_conn;

namespace kestrel::db {

struct Migration;
struct Compression;

// Empty fields fall back to libpq's own defaults (PGHOST, PGUSER, ~/.pgpass,
// the local socket, ...).
struct ConnectionOptions {
    std::string host;
    std::optional<int> port;
    std::string dbname = "kestrel";
    std::string user;
    std::string password;  // never logged
    std::string sslmode;
    // A statement running longer is cancelled by the server and fails; zero
    // means no limit. Long enough for a backtest's large quote loads.
    std::chrono::milliseconds statement_timeout{300'000};
    // A path on the database's disk, to warn at startup when that disk is
    // nearly full (LowDiskMessage); empty for no check. Not a connection
    // setting.
    std::string disk_path;
};

// The warning for a database disk with `available` of `capacity` bytes
// free at `path`, when that is under 10% or 5 GB; nullopt otherwise.
std::optional<std::string> LowDiskMessage(const std::string& path,
                                          std::uintmax_t available,
                                          std::uintmax_t capacity);

// One PostgreSQL connection, serialised by a mutex so the stream thread and
// the main thread can share it. Reconnects once if the connection has dropped.
// SQL values always travel as bind parameters, never spliced into the text.
class Database {
   public:
    ~Database();
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    static types::Result<std::unique_ptr<Database>> Connect(
        const ConnectionOptions& options);

    // Creates the timescaledb extension and applies every schema migration
    // that has not been applied yet, then turns on compression for the
    // quote, market trade and bar hypertables if it is off and TimescaleDB
    // offers it (its community edition; the Apache-only build does not).
    // Safe to call on every startup and from several processes at once.
    // Fails, applying nothing, when schema_migrations disagrees with this
    // build's migrations (a version recorded under another name, or missing
    // below a recorded one); a database migrated by a newer build is only
    // warned about. A failed migration leaves nothing of itself behind and
    // its error names it (unless its SQL ended its own transaction; see
    // src/db/migrations.hpp); those before it stay applied. A compression
    // failure is only logged, but a connection lost while turning on
    // compression fails Migrate, though the migrations are applied and
    // recorded: the connection does not reconnect while Migrate runs.
    // Concurrent calls on the same Database are refused; callers migrating at
    // once use their own connections.
    types::Result<void> Migrate();

    // Rows come back as text; a SQL NULL is nullopt.
    using Row = std::vector<std::optional<std::string>>;

    // Runs one statement with `$1..$n` parameters (nullopt binds NULL).
    types::Result<std::vector<Row>> Query(
        const std::string& sql,
        const std::vector<std::optional<std::string>>& params = {});

    class Transaction {
       public:
        Transaction(const Transaction&) = delete;
        Transaction& operator=(const Transaction&) = delete;
        Transaction(Transaction&& other) noexcept
            : mDatabase(std::exchange(other.mDatabase, nullptr)) {}
        Transaction& operator=(Transaction&&) = delete;
        ~Transaction() noexcept;

        // Commits the open transaction. Fails without committing when the
        // connection was lost or the transaction was aborted or ended early.
        types::Result<void> Commit();

       private:
        friend class Database;
        explicit Transaction(Database* database) : mDatabase(database) {}
        Database* mDatabase;
    };

    // Opens a `BEGIN` transaction on this connection, suppressing automatic
    // reconnects until `Commit` returns or `Transaction` rolls back on
    // destruction. Nested transactions and starting one during `Migrate` are
    // refused.
    types::Result<Transaction> BeginTransaction();

   private:
    friend struct MigrationRunner;
    Database(ConnectionOptions options, pg_conn* conn);
    // Reconnects a dropped connection, except while Migrate holds the
    // migration lock or a caller holds an open Transaction.
    types::Result<void> EnsureConnected();
    types::Result<void> CommitTransaction();
    void RollbackTransaction() noexcept;
    // Query without the lock or the reconnect; mMutex must be held.
    types::Result<std::vector<Row>> QueryLocked(
        const std::string& sql,
        const std::vector<std::optional<std::string>>& params);
    // Runs a script of several statements in a single transaction.
    types::Result<void> ExecScript(const std::string& sql);
    // ExecScript without the lock or the reconnect; mMutex must be held.
    types::Result<void> ExecLocked(const std::string& sql);
    // Runs these migrations and compressions; Migrate() passes Kestrel's own.
    types::Result<void> Migrate(const Migration* migrations,
                                std::size_t migration_count,
                                const Compression* compressions,
                                std::size_t compression_count);
    // Runs one migration and records it, in one transaction.
    types::Result<void> ApplyMigration(const Migration& migration);
    // Takes Migrate's lock and stops reconnecting until UnlockMigrations.
    types::Result<void> LockMigrations();
    // Releases Migrate's lock (rolling back any stranded transaction first),
    // unless the session holding it is gone, and lets the connection reconnect
    // again.
    void UnlockMigrations() noexcept;
    // Migrate's compression step: logs a failure rather than returning it,
    // since the tables work the same uncompressed.
    void EnableCompression(const Compression* compressions,
                           std::size_t compression_count);

    ConnectionOptions mOptions;
    std::mutex mMutex;
    pg_conn* mConn;
    // Migrate holds the migration lock on mConn's session.
    bool mMigrating = false;
    // A caller holds an open Transaction on mConn's session.
    bool mInTransaction = false;
};

}  // namespace kestrel::db
