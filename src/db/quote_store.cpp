#include "kestrel/db/quote_store.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <limits>

#include "sql_rows.hpp"

namespace kestrel::db {

using types::ErrorCategory;
using types::MakeError;
using types::Result;

namespace {

constexpr std::size_t kColumns = 12;
// PostgreSQL allows 65535 bind parameters per statement.
constexpr std::size_t kRowsPerInsert = 1000;
// Serialises quote numbering across processes; disjoint from Migrate's
// advisory lock (7452135901) and the test harness's (7452135902).
constexpr const char* kLockQuoteSeqSql =
    "SELECT pg_advisory_xact_lock(7452135903)";

std::string InsertSql(std::size_t rows) {
    std::string sql =
        "INSERT INTO quotes (venue, symbol, seq, received_time, exchange_time, "
        "bid, bid_size, ask, ask_size, last, last_size, last_taker_side) "
        "VALUES ";
    for (std::size_t r = 0; r < rows; ++r) {
        sql += r ? ", (" : "(";
        for (std::size_t c = 0; c < kColumns; ++c) {
            sql += (c ? ", $" : "$") + std::to_string(r * kColumns + c + 1);
        }
        sql += ")";
    }
    // A quote already stored (a retried flush whose earlier batch went in)
    // is skipped, not an error.
    sql +=
        " ON CONFLICT (venue, symbol, received_time, seq) DO NOTHING "
        "RETURNING 1";
    return sql;
}

std::optional<std::string> Text(const std::optional<types::Decimal>& d) {
    return d ? std::optional<std::string>(d->ToString()) : std::nullopt;
}

}  // namespace

Result<std::size_t> QuoteStore::Save(std::span<const types::Quote> quotes) {
    std::size_t written = 0;  // sent
    std::size_t stored = 0;   // new
    while (written < quotes.size()) {
        const auto batch = quotes.subspan(
            written, std::min(kRowsPerInsert, quotes.size() - written));
        std::vector<std::optional<std::string>> params;
        params.reserve(batch.size() * kColumns);
        for (const auto& q : batch) {
            params.emplace_back(q.venue);
            params.emplace_back(q.symbol);
            params.emplace_back(std::to_string(q.seq));
            params.emplace_back(types::FormatIso8601(q.received_time));
            params.emplace_back(
                q.exchange_time ? std::optional<std::string>(
                                      types::FormatIso8601(*q.exchange_time))
                                : std::nullopt);
            params.emplace_back(Text(q.bid));
            params.emplace_back(Text(q.bid_size));
            params.emplace_back(Text(q.ask));
            params.emplace_back(Text(q.ask_size));
            params.emplace_back(Text(q.last));
            params.emplace_back(Text(q.last_size));
            params.emplace_back(q.last_taker_side
                                    ? std::optional<std::string>(
                                          types::ToString(*q.last_taker_side))
                                    : std::nullopt);
        }
        auto result = mDatabase->Query(InsertSql(batch.size()), params);
        if (!result) {
            return std::unexpected(result.error());
        }
        stored += result->size();
        written += batch.size();
    }
    return stored;
}

Result<std::size_t> QuoteStore::Append(std::span<const types::Quote> quotes) {
    if (quotes.empty()) {
        return 0;
    }
    if (auto begun = mDatabase->Query("BEGIN"); !begun) {
        return std::unexpected(begun.error());
    }
    bool done = false;
    struct Rollback {
        Database& db;
        bool& done;
        ~Rollback() {
            if (!done) {
                try {
                    if (auto r = db.Query("ROLLBACK"); !r) {
                        spdlog::debug("quotes: rollback failed: {}",
                                      r.error().ToString());
                    }
                } catch (...) {
                    std::fputs("quotes: rollback failed\n", stderr);
                }
            }
        }
    } rollback{*mDatabase, done};

    if (auto locked = mDatabase->Query(kLockQuoteSeqSql); !locked) {
        return std::unexpected(locked.error());
    }
    std::map<std::pair<std::string, types::Symbol>, std::int64_t> next_seq;
    std::vector<types::Quote> numbered;
    numbered.reserve(quotes.size());
    for (const auto& q : quotes) {
        const auto key = std::make_pair(q.venue, q.symbol);
        auto it = next_seq.find(key);
        if (it == next_seq.end()) {
            auto stored = LastSeq(q.venue, q.symbol);
            if (!stored) {
                return std::unexpected(stored.error());
            }
            const auto floor_it = mLastSeq.find(key);
            const std::int64_t floor =
                floor_it != mLastSeq.end() ? floor_it->second : 0;
            const std::int64_t base =
                std::max({std::int64_t{0}, floor, *stored});
            it = next_seq.emplace(key, base).first;
        }
        if (it->second == std::numeric_limits<std::int64_t>::max()) {
            return MakeError(ErrorCategory::kInternal,
                             "quotes: seq overflow for " + q.symbol);
        }
        types::Quote copy = q;
        copy.seq = ++it->second;
        numbered.push_back(std::move(copy));
    }
    auto saved = Save(numbered);
    if (!saved) {
        return std::unexpected(saved.error());
    }
    if (auto committed = mDatabase->Query("COMMIT"); !committed) {
        if (committed.error().provider_code.has_value()) {
            done = true;  // PostgreSQL already ended the transaction block
        }
        return std::unexpected(committed.error());
    }
    done = true;
    for (const auto& [key, seq] : next_seq) {
        mLastSeq[key] = seq;
    }
    return *saved;
}

Result<std::vector<types::Quote>> QuoteStore::Load(const std::string& venue,
                                                   const types::Symbol& symbol,
                                                   types::Timestamp start,
                                                   types::Timestamp end) {
    auto rows = mDatabase->Query(
        "SELECT seq, (extract(epoch FROM received_time) * 1000)::bigint, "
        "(extract(epoch FROM exchange_time) * 1000)::bigint, bid, bid_size, "
        "ask, ask_size, last, last_size, last_taker_side FROM quotes WHERE "
        "venue = $1 AND "
        "symbol = $2 AND received_time >= $3 AND received_time < $4 "
        "ORDER BY seq",
        {venue, symbol, types::FormatIso8601(start),
         types::FormatIso8601(end)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<types::Quote> quotes;
    quotes.reserve(rows->size());
    for (const auto& row : *rows) {
        if (row.size() < 10) {
            return MakeError(ErrorCategory::kParse,
                             "quotes: row has fewer than 10 columns");
        }
        types::Quote q;
        q.venue = venue;
        q.symbol = symbol;
        auto seq = sql::ParseInt(row[0], "quotes: seq");
        auto received = sql::ParseMillis(row[1], "quotes: received_time");
        if (!seq || !received) {
            return std::unexpected(!seq ? seq.error() : received.error());
        }
        q.seq = *seq;
        q.received_time = *received;
        if (row[2]) {
            auto exchange = sql::ParseMillis(row[2], "quotes: exchange_time");
            if (!exchange) {
                return std::unexpected(exchange.error());
            }
            q.exchange_time = *exchange;
        }
        std::optional<types::Decimal>* const dec_fields[] = {
            &q.bid, &q.bid_size, &q.ask, &q.ask_size, &q.last, &q.last_size};
        for (std::size_t i = 0; i < 6; ++i) {
            auto parsed = sql::ParseOptional(row[3 + i], "quotes: decimal");
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            *dec_fields[i] = *parsed;
        }
        if (row[9]) {
            if (*row[9] != "buy" && *row[9] != "sell") {
                return MakeError(
                    ErrorCategory::kParse,
                    "quotes: bad last_taker_side '" + *row[9] + "'");
            }
            q.last_taker_side =
                *row[9] == "buy" ? types::Side::kBuy : types::Side::kSell;
        }
        quotes.push_back(std::move(q));
    }
    return quotes;
}

Result<std::int64_t> QuoteStore::LastSeq(const std::string& venue,
                                         const types::Symbol& symbol) {
    // Find the newest timestamp first via ordered ChunkAppend (stops at the
    // newest chunk for this symbol), then take MAX(seq) from the previous UTC
    // day's midnight (24-48 h back, inside `compress_after = 2 days` and on a
    // 1-day chunk edge) so older compressed chunks are pruned instead of
    // decompressed while delayed flushes and clock steps up to a day still
    // count. After a multi-day gap (e.g. a weekend), ChunkAppend stops at the
    // newest pre-gap chunk once.
    auto latest = mDatabase->Query(
        "SELECT (date_trunc('day', received_time AT TIME ZONE 'UTC') - "
        "INTERVAL '1 day') AT TIME ZONE 'UTC', received_time FROM quotes "
        "WHERE venue = $1 AND symbol = $2 "
        "ORDER BY received_time DESC, seq DESC LIMIT 1",
        {venue, symbol});
    if (!latest) {
        return std::unexpected(latest.error());
    }
    if (latest->empty()) {
        return 0;
    }
    if ((*latest)[0].size() < 2 || !(*latest)[0][0] || !(*latest)[0][1]) {
        return MakeError(ErrorCategory::kParse,
                         "quotes: empty latest timestamp row");
    }
    auto rows = mDatabase->Query(
        "SELECT COALESCE(MAX(seq), 0) FROM quotes WHERE venue = $1 AND "
        "symbol = $2 AND received_time >= $3::timestamptz AND "
        "received_time <= $4::timestamptz",
        {venue, symbol, (*latest)[0][0], (*latest)[0][1]});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    if (rows->empty() || (*rows)[0].empty()) {
        return MakeError(ErrorCategory::kParse, "quotes: empty last seq row");
    }
    return sql::ParseInt((*rows)[0][0], "quotes: last seq");
}

QuoteWriter::QuoteWriter(std::shared_ptr<Database> database,
                         std::chrono::milliseconds flush_interval)
    : mStore(std::move(database)),
      mInterval(flush_interval),
      mThread([this] { Run(); }) {}

QuoteWriter::~QuoteWriter() { (void)Close(); }

bool QuoteWriter::Close() {
    if (mThread.joinable()) {
        {
            std::lock_guard lock(mMutex);
            mStopping = true;
        }
        mWake.notify_all();
        mThread.join();
        return Flush();
    }
    std::lock_guard lock(mMutex);
    return mBuffer.empty();
}

Result<void> QuoteWriter::Prime(const std::string& venue,
                                const std::vector<types::Symbol>& symbols) {
    std::lock_guard flush_lock(mFlushMutex);
    for (const types::Symbol& symbol : symbols) {
        auto last = mStore.LastSeq(venue, symbol);
        if (!last) {
            return std::unexpected(last.error());
        }
    }
    return {};
}

void QuoteWriter::Push(const types::Quote& quote) {
    bool full = false;
    {
        std::lock_guard lock(mMutex);
        mBuffer.push_back(quote);
        full = mBuffer.size() >= kMaxBatch;
    }
    if (full) {
        mWake.notify_one();
    }
}

data::QuoteCallback QuoteWriter::MakeStreamSink() {
    return [this](const types::Quote& q) {
        try {
            Push(q);
        } catch (const std::exception& e) {
            spdlog::error("store quote {}: {}", q.symbol, e.what());
        }
    };
}

bool QuoteWriter::Flush() {
    std::lock_guard flush_lock(mFlushMutex);
    std::vector<types::Quote> batch;
    {
        std::lock_guard lock(mMutex);
        batch.swap(mBuffer);
    }
    if (batch.empty()) {
        return true;
    }
    auto saved = mStore.Append(batch);
    if (saved) {
        return true;
    }
    spdlog::error("store quotes: {} ({} quotes kept for retry)",
                  saved.error().ToString(), batch.size());
    std::lock_guard lock(mMutex);
    // Failed quotes are older than anything pushed since; put them back first.
    batch.insert(batch.end(), std::make_move_iterator(mBuffer.begin()),
                 std::make_move_iterator(mBuffer.end()));
    if (batch.size() > kMaxBuffered) {
        const auto drop = batch.size() - kMaxBuffered;
        spdlog::error("store quotes: dropping {} oldest quotes", drop);
        batch.erase(batch.begin(),
                    batch.begin() + static_cast<std::ptrdiff_t>(drop));
    }
    mBuffer = std::move(batch);
    return false;
}

void QuoteWriter::Run() {
    std::unique_lock lock(mMutex);
    while (!mStopping) {
        mWake.wait_for(lock, mInterval, [this] {
            return mStopping || mBuffer.size() >= kMaxBatch;
        });
        if (mStopping) {
            break;
        }
        lock.unlock();
        Flush();
        lock.lock();
    }
}

}  // namespace kestrel::db
