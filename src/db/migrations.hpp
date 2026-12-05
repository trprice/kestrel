#pragma once

#include <span>
#include <utility>
#include <vector>

#include "kestrel/db/database.hpp"

namespace kestrel::db {

// One schema change. `sql` may hold several statements; Migrate runs them and
// records `version` in schema_migrations in one transaction, so the SQL must
// not end that transaction itself (COMMIT, ROLLBACK, END) or use a statement
// that cannot run inside one (VACUUM, CREATE INDEX CONCURRENTLY). Migrate
// sees only the transaction state after the SQL, without parsing it: SQL
// that ends the transaction and leaves none open is reported, unrecorded,
// as maybe partly applied. SQL that ends it and then opens another (COMMIT;
// BEGIN; ...) goes unnoticed: Migrate commits and records it, or reports a
// failing statement after the BEGIN as a plain failure, though what came
// before the COMMIT stays applied.
struct Migration {
    int version;
    const char* name;
    const char* sql;
};

// Append-only: never edit, renumber or rename a migration that has shipped
// (Migrate refuses a database that recorded another name for its version);
// add a new one. Note that `quotes`, `market_trades` and `bars` may have
// compressed chunks (see Compressions()), which restrict column-type
// changes, new constraints and whole-table UPDATEs unless affected chunks are
// decompressed first.
const std::vector<Migration>& Migrations();

// Checks that versions are positive and strictly increasing and every
// migration has a non-blank name and SQL.
types::Result<void> CheckMigrationList(std::span<const Migration> migrations);

// A hypertable's TimescaleDB compression: chunks wholly older than
// `compress_after` are compressed by a background policy, in segments per
// `segment_by` value, each ordered by `order_by`. SQL fragments, constants.
struct Compression {
    const char* table;
    const char* segment_by;
    const char* order_by;
    const char* compress_after;  // a PostgreSQL interval
};

// The hypertables Migrate compresses, where TimescaleDB allows it.
const std::vector<Compression>& Compressions();

// Checks that every compression entry has non-blank SQL fragments.
types::Result<void> CheckCompressionList(
    std::span<const Compression> compressions);

// Internal seam for Database::Migrate's lock guard and custom-list tests.
struct MigrationRunner {
    static types::Result<void> Migrate(
        Database& database, std::span<const Migration> migrations,
        std::span<const Compression> compressions = {}) {
        return database.Migrate(migrations.data(), migrations.size(),
                                compressions.data(), compressions.size());
    }

    // Holds Database's migration lock and mMigrating flag until destruction,
    // releasing both on every exit path (exceptions included).
    class ScopedLock {
       public:
        ScopedLock(const ScopedLock&) = delete;
        ScopedLock& operator=(const ScopedLock&) = delete;
        ScopedLock(ScopedLock&& other) noexcept
            : mDatabase(std::exchange(other.mDatabase, nullptr)) {}
        ScopedLock& operator=(ScopedLock&&) = delete;
        ~ScopedLock() noexcept {
            if (mDatabase != nullptr) {
                mDatabase->UnlockMigrations();
            }
        }

        static types::Result<ScopedLock> Acquire(Database& database) {
            if (auto ok = database.LockMigrations(); !ok) {
                return std::unexpected(ok.error());
            }
            return ScopedLock(&database);
        }

       private:
        explicit ScopedLock(Database* database) : mDatabase(database) {}
        Database* mDatabase;
    };
};

inline types::Result<void> Migrate(
    Database& database, std::span<const Migration> migrations,
    std::span<const Compression> compressions = {}) {
    return MigrationRunner::Migrate(database, migrations, compressions);
}

}  // namespace kestrel::db
