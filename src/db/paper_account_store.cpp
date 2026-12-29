#include "kestrel/db/paper_account_store.hpp"

#include <algorithm>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <thread>
#include <utility>

#include "kestrel/util/json.hpp"
#include "sql_rows.hpp"

namespace kestrel::db {

using trading::PaperAccountState;
using types::Decimal;
using types::ErrorCategory;
using types::MakeError;
using types::Result;

namespace {

// A save holds up the thread that filled the order: it gives up well before
// the general statement timeout, and is tried again.
constexpr std::chrono::seconds kStatementTimeout{10};
constexpr std::chrono::milliseconds kLockPoll{100};
constexpr int kStateVersion = 1;
constexpr const char* kLostMessage = "another process has the paper account";

std::string Text(const Decimal& d) { return d.Normalized().ToString(); }

nlohmann::json TermsJson(const PaperAccountTerms& terms) {
    std::vector<std::string> strategies = terms.strategies;
    std::ranges::sort(strategies);
    nlohmann::json balances = nlohmann::json::object();
    for (const auto& [asset, amount] : terms.initial_balances) {
        balances[asset] = Text(amount);
    }
    return {{"venue", terms.venue},
            {"strategies", strategies},
            {"initial_balances", balances},
            {"default_quote_asset", terms.default_quote_asset},
            {"allow_short", terms.allow_short}};
}

// The names of the terms that differ, joined; empty if none does.
std::string Differing(const nlohmann::json& saved, const nlohmann::json& now) {
    std::string names;
    for (const auto& [key, value] : now.items()) {
        const auto it = saved.find(key);
        if (it == saved.end() || *it != value) {
            names += (names.empty() ? "" : ", ") + key;
        }
    }
    return names;
}

Decimal ReadDecimal(const nlohmann::json& value) {
    auto parsed = util::JsonDecimal(value);
    if (!parsed) {
        throw std::invalid_argument(parsed.error().message);
    }
    return *parsed;
}

types::Timestamp ReadTime(const nlohmann::json& value) {
    return types::FromEpochMillis(value.get<std::int64_t>());
}

}  // namespace

std::string PaperAccountToJson(const PaperAccountState& state) {
    nlohmann::json json = {{"version", kStateVersion},
                           {"next_order", state.next_order},
                           {"next_oco", state.next_oco},
                           {"next_fill", state.next_fill},
                           {"balances", nlohmann::json::object()},
                           {"shorts", nlohmann::json::array()},
                           {"positions", nlohmann::json::array()},
                           {"recent_fills", nlohmann::json::array()}};
    for (const auto& [asset, amount] : state.balances) {
        json["balances"][asset] = Text(amount);
    }
    for (const auto& s : state.shorts) {
        json["shorts"].push_back(
            {{"base_asset", s.base_asset},
             {"symbol", s.symbol},
             {"quote_asset", s.quote_asset},
             {"collateral", Text(s.collateral)},
             {"unsettled_borrow", Text(s.unsettled_borrow)},
             {"borrow_carry", Text(s.borrow_carry)},
             {"last_accrual", types::ToEpochMillis(s.last_accrual)},
             {"last_mark", Text(s.last_mark)}});
    }
    for (const auto& p : state.positions) {
        json["positions"].push_back({{"symbol", p.symbol},
                                     {"quantity", Text(p.quantity)},
                                     {"average_price", Text(p.average_price)},
                                     {"realized", Text(p.realized_pnl)}});
    }
    for (const auto& f : state.recent_fills) {
        json["recent_fills"].push_back(
            {{"fill_id", f.fill_id},
             {"order_id", f.order_id},
             {"client_order_id", f.client_order_id},
             {"symbol", f.symbol},
             {"buy", f.side == types::Side::kBuy},
             {"quantity", Text(f.quantity)},
             {"price", Text(f.price)},
             {"fee", Text(f.fee)},
             {"fee_asset", f.fee_asset},
             {"maker", f.liquidity == types::Liquidity::kMaker},
             {"time", types::ToEpochMillis(f.time)}});
    }
    return json.dump();
}

Result<PaperAccountState> PaperAccountFromJson(std::string_view text) {
    const auto json = util::ParseJson(text);
    if (!json) {
        return std::unexpected(json.error());
    }
    PaperAccountState state;
    try {
        if (const int version = json->at("version").get<int>();
            version != kStateVersion) {
            throw std::invalid_argument("version " + std::to_string(version) +
                                        " is not one this build reads");
        }
        state.next_order = json->at("next_order").get<std::uint64_t>();
        state.next_oco = json->at("next_oco").get<std::uint64_t>();
        state.next_fill = json->at("next_fill").get<std::uint64_t>();
        for (const auto& [asset, amount] : json->at("balances").items()) {
            state.balances[asset] = ReadDecimal(amount);
        }
        for (const auto& s : json->at("shorts")) {
            state.shorts.push_back({s.at("base_asset").get<std::string>(),
                                    s.at("symbol").get<std::string>(),
                                    s.at("quote_asset").get<std::string>(),
                                    ReadDecimal(s.at("collateral")),
                                    ReadDecimal(s.at("unsettled_borrow")),
                                    ReadDecimal(s.at("borrow_carry")),
                                    ReadTime(s.at("last_accrual")),
                                    ReadDecimal(s.at("last_mark"))});
        }
        for (const auto& p : json->at("positions")) {
            state.positions.push_back({p.at("symbol").get<std::string>(),
                                       ReadDecimal(p.at("quantity")),
                                       ReadDecimal(p.at("average_price")),
                                       ReadDecimal(p.at("realized"))});
        }
        for (const auto& f : json->at("recent_fills")) {
            types::Fill fill;
            fill.fill_id = f.at("fill_id").get<std::string>();
            fill.order_id = f.at("order_id").get<std::string>();
            fill.client_order_id = f.at("client_order_id").get<std::string>();
            fill.symbol = f.at("symbol").get<std::string>();
            fill.side = f.at("buy").get<bool>() ? types::Side::kBuy
                                                : types::Side::kSell;
            fill.quantity = ReadDecimal(f.at("quantity"));
            fill.price = ReadDecimal(f.at("price"));
            fill.fee = ReadDecimal(f.at("fee"));
            fill.fee_asset = f.at("fee_asset").get<std::string>();
            fill.liquidity = f.at("maker").get<bool>()
                                 ? types::Liquidity::kMaker
                                 : types::Liquidity::kTaker;
            fill.time = ReadTime(f.at("time"));
            state.recent_fills.push_back(std::move(fill));
        }
    } catch (const std::exception& e) {
        return MakeError(ErrorCategory::kParse, e.what());
    }
    return state;
}

Result<std::unique_ptr<PaperAccountStore>> PaperAccountStore::Open(
    const ConnectionOptions& options, const std::string& name,
    const PaperAccountTerms& terms, std::chrono::milliseconds lock_wait) {
    ConnectionOptions own = options;
    own.statement_timeout = kStatementTimeout;
    auto database = Database::Connect(own);
    if (!database) {
        return std::unexpected(database.error());
    }
    std::unique_ptr<PaperAccountStore> store(
        new PaperAccountStore(std::move(*database), name));
    const std::string what = "paper account '" + name + "'";

    for (auto waited = std::chrono::milliseconds::zero();;
         waited += kLockPoll) {
        auto locked = store->TryLock();
        if (!locked) {
            return std::unexpected(locked.error());
        }
        if (*locked) {
            break;
        }
        if (waited >= lock_wait) {
            return MakeError(ErrorCategory::kRejected,
                             what + " is in use by another process");
        }
        std::this_thread::sleep_for(kLockPoll);
    }

    const nlohmann::json now = TermsJson(terms);
    auto rows = store->mDatabase->Query(
        "INSERT INTO paper_accounts (name, terms) VALUES ($1, $2) "
        "ON CONFLICT (name) DO NOTHING",
        {name, now.dump()});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    rows = store->mDatabase->Query(
        "SELECT account_id, terms, state, owner, saved_at::text, "
        "gen_random_uuid()::text FROM paper_accounts WHERE name = $1",
        {name});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    if (rows->size() != 1 || rows->front().size() < 6 || !rows->front()[5]) {
        return MakeError(ErrorCategory::kInternal, what + " was not created");
    }
    const auto& row = rows->front();
    auto id = sql::ParseInt(row[0], "paper_accounts: account_id");
    if (!id) {
        return std::unexpected(id.error());
    }
    store->mAccountId = *id;
    // With nothing saved the run that created it never traded: whatever its
    // terms were, this run's replace them.
    if (row[2]) {
        const auto saved_terms = util::ParseJson(row[1].value_or(""));
        if (!saved_terms) {
            return MakeError(ErrorCategory::kParse,
                             what + ": its terms cannot be read: " +
                                 saved_terms.error().message);
        }
        if (const auto differing = Differing(*saved_terms, now);
            !differing.empty()) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                what + " was opened with other settings (" + differing +
                    "); use those, or another account name to start afresh");
        }
        auto state = PaperAccountFromJson(*row[2]);
        if (!state) {
            return MakeError(ErrorCategory::kParse,
                             what +
                                 " cannot be read: " + state.error().message +
                                 "; use another account name to start afresh");
        }
        store->mResumed = std::move(*state);
    }
    // Not claimed yet: the first Save does that, if the row is still as read.
    store->mTerms = now.dump();
    store->mFoundOwner = row[3];
    store->mFoundSavedAt = row[4];
    store->mOwner = *row[5];
    return store;
}

Result<bool> PaperAccountStore::TryLock() {
    auto rows = mDatabase->Query(
        "SELECT pg_try_advisory_lock(hashtextextended("
        "'kestrel paper account ' || $1, 0)), pg_backend_pid()",
        {mName});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    if (rows->empty() || rows->front().size() < 2 || !rows->front()[1]) {
        return MakeError(ErrorCategory::kParse, "advisory lock: no answer");
    }
    if (rows->front()[0] != "t") {
        return false;
    }
    mBackend = *rows->front()[1];
    return true;
}

Result<void> PaperAccountStore::KeepLock() {
    auto rows = mDatabase->Query("SELECT pg_backend_pid()");
    if (!rows) {
        return std::unexpected(rows.error());
    }
    if (!rows->empty() && !rows->front().empty() &&
        rows->front()[0] == mBackend) {
        return {};
    }
    // Not having it is no error: the server may not have noticed yet that
    // the old connection is gone. The next save asks again.
    if (auto locked = TryLock(); !locked) {
        return std::unexpected(locked.error());
    }
    return {};
}

Result<void> PaperAccountStore::Keep() {
    if (mLost) {
        return {};
    }
    // A lost connection shows only as a query fails; the next reconnects.
    if (!KeepLock()) {
        if (auto kept = KeepLock(); !kept) {
            return kept;
        }
    }
    auto rows = mDatabase->Query(
        "SELECT owner FROM paper_accounts WHERE account_id = $1",
        {std::to_string(mAccountId)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    mLost = rows->size() != 1 || rows->front().empty() ||
            rows->front()[0] != mOwner;
    return {};
}

Result<void> PaperAccountStore::Save(const PaperAccountState& state,
                                     std::span<const NewFill> fills) {
    if (mLost) {
        return MakeError(ErrorCategory::kRejected, kLostMessage);
    }
    if (auto kept = KeepLock(); !kept) {
        return kept;
    }
    auto transaction = mDatabase->BeginTransaction();
    if (!transaction) {
        return std::unexpected(transaction.error());
    }
    auto updated = mDatabase->Query(
        "UPDATE paper_accounts SET state = $3, saved_at = clock_timestamp(), "
        "owner = $2, terms = $4 WHERE account_id = $1 AND (owner = $2 OR "
        "(owner IS NOT DISTINCT FROM $5 AND "
        "saved_at IS NOT DISTINCT FROM $6::timestamptz)) "
        "RETURNING account_id",
        {std::to_string(mAccountId), mOwner, PaperAccountToJson(state), mTerms,
         mFoundOwner, mFoundSavedAt});
    if (!updated) {
        return std::unexpected(updated.error());
    }
    if (updated->empty()) {
        mLost = true;
        return MakeError(ErrorCategory::kRejected, kLostMessage);
    }
    std::vector<const NewFill*> recorded;
    for (const auto& fill : fills) {
        if (fill.run_id != 0) {
            recorded.push_back(&fill);
        }
    }
    for (std::size_t first = 0; first < recorded.size();
         first += sql::kRowsPerInsert) {
        const std::size_t count =
            std::min(sql::kRowsPerInsert, recorded.size() - first);
        std::vector<std::optional<std::string>> params;
        params.reserve(count * (1 + sql::kFillColumns));
        for (std::size_t i = first; i < first + count; ++i) {
            params.emplace_back(std::to_string(recorded[i]->run_id));
            sql::AppendFill(params, recorded[i]->fill);
        }
        auto inserted = mDatabase->Query(
            std::string("INSERT INTO fills (run_id, ") + sql::kFillColumnNames +
                ") VALUES " + sql::Values(count, 1 + sql::kFillColumns) +
                " ON CONFLICT (run_id, fill_id) DO NOTHING",
            params);
        if (!inserted) {
            return std::unexpected(inserted.error());
        }
    }
    for (const std::int64_t run_id : mUnlinkedRuns) {
        auto linked = mDatabase->Query(
            "UPDATE runs SET paper_account_id = $2 WHERE run_id = $1 "
            "RETURNING run_id",
            {std::to_string(run_id), std::to_string(mAccountId)});
        if (!linked) {
            return std::unexpected(linked.error());
        }
        if (linked->empty()) {
            return MakeError(ErrorCategory::kNotFound,
                             "no run " + std::to_string(run_id));
        }
    }
    if (auto committed = transaction->Commit(); !committed) {
        return committed;
    }
    mUnlinkedRuns.clear();
    return {};
}

Result<void> PaperAccountStateStore::Save(const std::string& key,
                                          const std::string& value) {
    if (mAccount->Lost()) {
        return MakeError(ErrorCategory::kRejected, kLostMessage);
    }
    return mInner->Save(key, value);
}

Result<void> PaperAccountStateStore::Erase(const std::string& key) {
    if (mAccount->Lost()) {
        return MakeError(ErrorCategory::kRejected, kLostMessage);
    }
    return mInner->Erase(key);
}

}  // namespace kestrel::db
