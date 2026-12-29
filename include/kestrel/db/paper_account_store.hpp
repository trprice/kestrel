#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/db/database.hpp"
#include "kestrel/strategy/state_store.hpp"
#include "kestrel/trading/paper_account.hpp"
#include "kestrel/types/decimal.hpp"
#include "kestrel/types/error.hpp"

namespace kestrel::db {

// What a paper account was opened with. A run that would trade it on other
// terms is refused: its balances and P&L would not mean what they say.
struct PaperAccountTerms {
    std::string venue;                    // the data source's name
    std::vector<std::string> strategies;  // or slots, label=strategy; any order
    std::map<std::string, types::Decimal> initial_balances;
    std::string default_quote_asset;
    bool allow_short = false;
};

// The account as JSON and back (kParse for text that is not one).
std::string PaperAccountToJson(const trading::PaperAccountState& state);
types::Result<trading::PaperAccountState> PaperAccountFromJson(
    std::string_view text);

// A paper account in the `paper_accounts` table, by name. One process has it
// at a time: opening takes an advisory lock, held by the connection until the
// process ends however it ends, and the first Save marks the row as its own, so
// a process that lost its connection, and the lock with it, cannot write over
// the one that has the account next. One that opens the account and never saves
// changes nothing, for a process that lost the lock and is still running, or
// for the terms of an account not yet used.
class PaperAccountStore final : public trading::PaperAccountStore {
   public:
    // How long Open waits for the lock: a killed process's connection takes
    // the server a moment to notice.
    static constexpr std::chrono::seconds kLockWait{5};

    // Opens the account `name`, or creates it. The database must have been
    // migrated. Fails with kRejected while another process has it and
    // kInvalidArgument if it was opened on other terms, and with kParse,
    // leaving it as it was, if what is saved cannot be read.
    static types::Result<std::unique_ptr<PaperAccountStore>> Open(
        const ConnectionOptions& options, const std::string& name,
        const PaperAccountTerms& terms,
        std::chrono::milliseconds lock_wait = kLockWait);

    // The account as it was saved; nullopt for a new one.
    const std::optional<trading::PaperAccountState>& Resumed() const {
        return mResumed;
    }
    std::int64_t AccountId() const { return mAccountId; }
    // Marks `run_id` as a run on this account, for `report`, in the next Save:
    // a run that never makes the account its own is not linked. Call it before
    // the first Save.
    void LinkRun(std::int64_t run_id) { mUnlinkedRuns.push_back(run_id); }

    // The account and its new fills in one transaction. Fills already
    // recorded are left as they are. The first fails, with Lost, if another
    // process saved the account since Open read it.
    types::Result<void> Save(const trading::PaperAccountState& state,
                             std::span<const NewFill> fills) override;
    // Takes the advisory lock again if the connection was lost, and reads
    // whose account it is.
    types::Result<void> Keep() override;
    bool Lost() const override { return mLost; }

   private:
    PaperAccountStore(std::unique_ptr<Database> database, std::string name)
        : mDatabase(std::move(database)), mName(std::move(name)) {}

    // Whether the lock was free and is now this connection's.
    types::Result<bool> TryLock();
    // After a reconnect the lock is gone with the old connection: takes it
    // again, so that no other process opens the account meanwhile. If one
    // has, the save finds the row is no longer this process's.
    types::Result<void> KeepLock();

    std::unique_ptr<Database> mDatabase;
    std::string mName;
    std::int64_t mAccountId = 0;
    std::string mOwner;  // this process's, in the row once it has saved
    // The row as Open read it, which the first Save must still find.
    std::optional<std::string> mFoundOwner;
    std::optional<std::string> mFoundSavedAt;
    std::string mTerms;
    std::vector<std::int64_t> mUnlinkedRuns;
    std::string mBackend;  // the connection's pg_backend_pid, holding the lock
    std::optional<trading::PaperAccountState> mResumed;
    std::atomic<bool> mLost{false};
};

// The strategies' state and the risk counters that go with a paper account:
// `inner`, written only while the account is this process's (kRejected once
// it is Lost, which Save or Keep finds out), so that a run that lost it leaves
// them to the one that has it.
class PaperAccountStateStore final : public strategy::StateStore {
   public:
    PaperAccountStateStore(
        std::shared_ptr<strategy::StateStore> inner,
        std::shared_ptr<const trading::PaperAccountStore> account)
        : mInner(std::move(inner)), mAccount(std::move(account)) {}

    types::Result<std::optional<std::string>> Load(
        const std::string& key) override {
        return mInner->Load(key);
    }
    types::Result<void> Save(const std::string& key,
                             const std::string& value) override;
    types::Result<void> Erase(const std::string& key) override;

   private:
    std::shared_ptr<strategy::StateStore> mInner;
    std::shared_ptr<const trading::PaperAccountStore> mAccount;
};

}  // namespace kestrel::db
