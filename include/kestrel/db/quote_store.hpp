#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "kestrel/data/data_source.hpp"
#include "kestrel/db/database.hpp"
#include "kestrel/types/market.hpp"

namespace kestrel::db {

// Quotes in the `quotes` TimescaleDB hypertable, one row per delivered Quote
// (each already carries the latest known value of every field). Rows are
// keyed by (venue, symbol, received_time, seq); Append (used by QuoteWriter)
// assigns seq monotonically in PostgreSQL, while Save keeps caller-supplied
// seq values as given (for deterministic imports such as Databento).
class QuoteStore {
   public:
    explicit QuoteStore(std::shared_ptr<Database> database)
        : mDatabase(std::move(database)) {}

    // Returns how many of `quotes` were new. One already stored (same venue,
    // symbol, received_time and seq) is skipped, so a retried save is
    // harmless.
    types::Result<std::size_t> Save(std::span<const types::Quote> quotes);

    // Numbers `quotes` per (venue, symbol) past PostgreSQL's highest stored
    // seq (and this store's floor if retention dropped all rows) and saves
    // them in one locked transaction, so concurrent writers do not interleave.
    types::Result<std::size_t> Append(std::span<const types::Quote> quotes);

    // Highest stored seq for the symbol, 0 if there are no quotes yet.
    types::Result<std::int64_t> LastSeq(const std::string& venue,
                                        const types::Symbol& symbol);

    // start <= received_time < end, in arrival (seq) order.
    types::Result<std::vector<types::Quote>> Load(const std::string& venue,
                                                  const types::Symbol& symbol,
                                                  types::Timestamp start,
                                                  types::Timestamp end);

   private:
    std::shared_ptr<Database> mDatabase;
    std::map<std::pair<std::string, types::Symbol>, std::int64_t> mLastSeq;
};

// Decouples the WebSocket thread from the database: Push() only appends to a
// buffer, and a background thread writes it in batches. Quotes arrive far
// faster than one INSERT per quote could keep up with. A failed batch is kept
// and retried, up to kMaxBuffered quotes, after which the oldest are dropped.
class QuoteWriter {
   public:
    static constexpr std::size_t kMaxBatch = 1000;
    static constexpr std::size_t kMaxBuffered = 100'000;

    QuoteWriter(std::shared_ptr<Database> database,
                std::chrono::milliseconds flush_interval =
                    std::chrono::milliseconds(500));
    ~QuoteWriter();  // flushes what is left
    QuoteWriter(const QuoteWriter&) = delete;
    QuoteWriter& operator=(const QuoteWriter&) = delete;

    // Checks that each symbol's stored seq can be read before the stream
    // starts. Optional: Flush() reads the stored maximum on each batch.
    types::Result<void> Prime(const std::string& venue,
                              const std::vector<types::Symbol>& symbols);
    // Buffers `quote` without touching the database; Flush() assigns its seq
    // monotonically from PostgreSQL, overwriting whatever the caller set.
    void Push(const types::Quote& quote);
    // Callback for DataSource::StreamQuotes.
    data::QuoteCallback MakeStreamSink();

    // Writes everything buffered now, on the calling thread; false if a
    // batch failed (logged, and kept for the next flush).
    bool Flush();
    // Stops the background thread and flushes everything still buffered; false
    // if that final flush failed (logged). Idempotent; the destructor calls it.
    // Do not Push() after Close().
    bool Close();

   private:
    void Run();

    QuoteStore mStore;
    std::chrono::milliseconds mInterval;
    std::mutex mMutex;
    std::condition_variable mWake;
    std::vector<types::Quote> mBuffer;
    bool mStopping = false;
    std::mutex mFlushMutex;  // one writer at a time keeps batches in order
    std::thread mThread;
};

}  // namespace kestrel::db
