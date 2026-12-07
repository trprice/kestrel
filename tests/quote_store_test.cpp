// Integration tests; run only when KESTREL_TEST_DBNAME is set (see
// bar_store_test.cpp).

#include "kestrel/db/quote_store.hpp"

#include <barrier>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "db_fixture.hpp"
#include "error_lines.hpp"
#include "kestrel/db/bar_store.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using kestrel::testing::ErrorLines;

class QuoteStoreTest : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!kestrel::testing::DatabaseConfigured()) {
            GTEST_SKIP() << "KESTREL_TEST_DBNAME not set";
        }
        kVenue = kestrel::testing::CurrentTestPrefix("quote-store");
        auto database = kestrel::testing::ConnectTestDatabase();
        ASSERT_OK(database);
        mDatabase = std::move(*database);
        ASSERT_OK(
            mDatabase->Query("DELETE FROM quotes WHERE venue = $1", {kVenue}));
    }
    void TearDown() override {
        if (mDatabase) {
            (void)mDatabase->Query("DELETE FROM quotes WHERE venue = $1",
                                   {kVenue});
        }
    }

    types::Quote MakeQuote(std::int64_t ms) const {
        types::Quote q;
        q.seq = ms + 1;
        q.symbol = "BTC/USD";
        q.venue = kVenue;
        q.received_time = types::FromEpochMillis(mBaseMs + ms);
        q.bid = D("100.10");
        q.bid_size = D("1.5");
        q.ask = D("100.20");
        q.ask_size = D("2");
        return q;  // no last / exchange_time: stored as NULL
    }

    std::string kVenue;
    std::int64_t mBaseMs = 1'700'000'000'000;
    std::shared_ptr<db::Database> mDatabase;
};

TEST_F(QuoteStoreTest, RoundTripsQuotesIncludingMissingFields) {
    db::QuoteStore store(mDatabase);
    auto full = MakeQuote(1);
    full.exchange_time = types::FromEpochMillis(1'700'000'000'000);
    full.last = D("100.15");
    full.last_size = D("0.25");
    full.last_taker_side = types::Side::kSell;
    const std::vector<types::Quote> quotes = {MakeQuote(0), full};
    auto saved = store.Save(quotes);
    ASSERT_OK(saved);
    EXPECT_EQ(*saved, 2U);

    auto loaded = store.Load(kVenue, "BTC/USD", quotes[0].received_time,
                             full.received_time + std::chrono::milliseconds(1));
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 2U);
    EXPECT_EQ((*loaded)[0].bid, D("100.10"));
    EXPECT_FALSE((*loaded)[0].last.has_value());
    EXPECT_FALSE((*loaded)[0].exchange_time.has_value());
    EXPECT_EQ((*loaded)[1].last, D("100.15"));
    EXPECT_EQ((*loaded)[1].last_size, D("0.25"));
    EXPECT_EQ((*loaded)[1].exchange_time, full.exchange_time);
    EXPECT_FALSE((*loaded)[0].last_taker_side.has_value());
    EXPECT_EQ((*loaded)[1].last_taker_side, types::Side::kSell);
}

// A flush that failed after some of its batches went in is retried whole.
TEST_F(QuoteStoreTest, SavingQuotesAgainSkipsTheStoredOnes) {
    db::QuoteStore store(mDatabase);
    std::vector<types::Quote> first;
    for (int i = 0; i < 3; ++i) {
        first.push_back(MakeQuote(i));
    }
    auto saved = store.Save(first);
    ASSERT_OK(saved);
    EXPECT_EQ(*saved, 3U);

    auto again = first;
    again.push_back(MakeQuote(3));
    auto resaved = store.Save(again);
    ASSERT_OK(resaved);
    EXPECT_EQ(*resaved, 1U);  // only the new one
    auto loaded = store.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                             MakeQuote(10).received_time);
    ASSERT_OK(loaded);
    EXPECT_EQ(loaded->size(), 4U);
}

TEST_F(QuoteStoreTest, WriterFlushesBufferedQuotesOnDestruction) {
    {
        db::QuoteWriter writer(mDatabase, std::chrono::hours(1));
        auto sink = writer.MakeStreamSink();
        for (int i = 0; i < 25; ++i) {
            sink(MakeQuote(i));
        }
    }
    db::QuoteStore store(mDatabase);
    auto loaded = store.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                             MakeQuote(100).received_time);
    ASSERT_OK(loaded);
    EXPECT_EQ(loaded->size(), 25U);
}

TEST_F(QuoteStoreTest, WriterNumbersSameMillisecondQuotesAcrossRestarts) {
    // Every quote shares one received_time; only seq can order them.
    auto quote = [this](const char* symbol, const std::string& bid) {
        auto q = MakeQuote(0);
        q.symbol = symbol;
        q.bid = D(bid.c_str());
        return q;
    };
    for (int run = 0; run < 2; ++run) {
        db::QuoteWriter writer(mDatabase, std::chrono::hours(1));
        for (int i = 0; i < 3; ++i) {
            writer.Push(quote("BTC/USD", std::to_string(run * 3 + i)));
            writer.Push(quote("ETH/USD", "7"));
        }
    }
    db::QuoteStore store(mDatabase);
    const auto start = MakeQuote(0).received_time;
    const auto end = MakeQuote(1).received_time;
    auto btc = store.Load(kVenue, "BTC/USD", start, end);
    ASSERT_OK(btc);
    ASSERT_EQ(btc->size(), 6U);
    for (std::size_t i = 0; i < btc->size(); ++i) {
        EXPECT_EQ((*btc)[i].seq, static_cast<std::int64_t>(i + 1));
        EXPECT_EQ((*btc)[i].bid, D(std::to_string(i).c_str()));
    }
    auto eth = store.Load(kVenue, "ETH/USD", start, end);
    ASSERT_OK(eth);
    ASSERT_EQ(eth->size(), 6U);
    EXPECT_EQ(eth->back().seq, 6);
}

TEST_F(QuoteStoreTest, WriterFlushesPeriodically) {
    db::QuoteWriter writer(mDatabase, std::chrono::milliseconds(20));
    writer.Push(MakeQuote(0));
    db::QuoteStore store(mDatabase);
    for (int i = 0; i < 100; ++i) {
        auto loaded = store.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                                 MakeQuote(1).received_time);
        ASSERT_OK(loaded);
        if (loaded->size() == 1U) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    FAIL() << "quote was never flushed";
}

TEST_F(QuoteStoreTest, WriterCloseFlushesAndIsIdempotent) {
    db::QuoteWriter writer(mDatabase, std::chrono::hours(1));
    for (int i = 0; i < 3; ++i) {
        writer.Push(MakeQuote(i));
    }
    EXPECT_TRUE(writer.Close());
    db::QuoteStore store(mDatabase);
    auto loaded = store.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                             MakeQuote(10).received_time);
    ASSERT_OK(loaded);
    EXPECT_EQ(loaded->size(), 3U);
    EXPECT_TRUE(writer.Close());
}

TEST_F(QuoteStoreTest, WriterCloseReportsFailureAndDestructorDoesNotRetry) {
    struct ReadOnlyGuard {
        std::shared_ptr<db::Database> db;
        ~ReadOnlyGuard() {
            if (db) {
                (void)db->Query("SET default_transaction_read_only = off");
            }
        }
    };

    ErrorLines errors;
    {
        ReadOnlyGuard ro{mDatabase};
        db::QuoteWriter writer(mDatabase, std::chrono::hours(1));
        ASSERT_OK(writer.Prime(kVenue, {"BTC/USD"}));
        ASSERT_OK(mDatabase->Query("SET default_transaction_read_only = on"));
        writer.Push(MakeQuote(0));
        EXPECT_FALSE(writer.Close());
        EXPECT_FALSE(writer.Close());
    }  // ~QuoteWriter() runs before ~ReadOnlyGuard() and must not retry Flush()
    EXPECT_EQ(errors.Count("store quotes:"), 1u);
}

TEST_F(QuoteStoreTest, WriterCloseRacesPeriodicFlushesWithoutLosingQuotes) {
    db::QuoteWriter writer(mDatabase, std::chrono::milliseconds(1));
    ASSERT_OK(writer.Prime(kVenue, {"BTC/USD"}));
    constexpr int kCount = 250;
    for (int i = 0; i < kCount; ++i) {
        writer.Push(MakeQuote(i));
    }
    EXPECT_TRUE(writer.Close());
    db::QuoteStore store(mDatabase);
    auto loaded = store.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                             MakeQuote(kCount + 1).received_time);
    ASSERT_OK(loaded);
    EXPECT_EQ(loaded->size(), static_cast<std::size_t>(kCount));
}

TEST_F(QuoteStoreTest, QuotesTableIsAHypertable) {
    auto rows = mDatabase->Query(
        "SELECT 1 FROM timescaledb_information.hypertables WHERE "
        "hypertable_name = 'quotes'");
    ASSERT_OK(rows);
    EXPECT_EQ(rows->size(), 1U);
}

TEST_F(QuoteStoreTest, QuotesKeepOnlyTheIndexesTheirQueriesUse) {
    auto rows = mDatabase->Query(
        "SELECT indexname FROM pg_indexes WHERE schemaname = current_schema() "
        "AND tablename = 'quotes' ORDER BY indexname");
    ASSERT_OK(rows);
    std::vector<std::string> names;
    for (const auto& row : *rows) {
        names.push_back(row.front().value_or(""));
    }
    EXPECT_EQ(names, (std::vector<std::string>{"quotes_seq_unique",
                                               "quotes_venue_symbol_seq"}));
}

TEST_F(QuoteStoreTest, LastSeqFindsTheNewestAcrossChunksAndClockSkew) {
    db::QuoteStore store(mDatabase);
    auto empty = store.LastSeq(kVenue, "BTC/USD");
    ASSERT_OK(empty);
    EXPECT_EQ(*empty, 0);

    // An older chunk (3 days earlier) and the newest chunk, where a small
    // backward clock step gave seq 5 an earlier received_time than seq 4.
    auto old_chunk = MakeQuote(0);
    old_chunk.seq = 3;
    old_chunk.received_time -= std::chrono::hours(72);
    auto q4 = MakeQuote(5000);
    q4.seq = 4;
    auto q5 = MakeQuote(0);  // 5 s earlier than q4, higher seq
    q5.seq = 5;
    ASSERT_OK(store.Save(std::vector<types::Quote>{old_chunk, q4, q5}));

    auto last = store.LastSeq(kVenue, "BTC/USD");
    ASSERT_OK(last);
    EXPECT_EQ(*last, 5);
}

TEST_F(QuoteStoreTest, TwoConnectionsFlushAlternatelyWithoutInterleavingSeq) {
    auto db2 = kestrel::testing::ConnectTestDatabase();
    ASSERT_OK(db2);
    ASSERT_NE(db2->get(), mDatabase.get());

    db::QuoteWriter writer1(mDatabase, std::chrono::hours(1));
    db::QuoteWriter writer2(*db2, std::chrono::hours(1));
    ASSERT_OK(writer1.Prime(kVenue, {"BTC/USD"}));
    ASSERT_OK(writer2.Prime(kVenue, {"BTC/USD"}));

    int next_bid = 0;
    const auto push_n = [&](db::QuoteWriter& writer, int count) {
        for (int i = 0; i < count; ++i) {
            // Same received_time across both recorders: seq alone orders them.
            auto q = MakeQuote(0);
            const auto bid = std::to_string(next_bid++);
            q.bid = D(bid.c_str());
            writer.Push(q);
        }
        EXPECT_TRUE(writer.Flush());
    };

    push_n(writer1, 3);
    push_n(writer2, 2);
    push_n(writer1, 4);
    push_n(writer2, 3);
    EXPECT_TRUE(writer1.Close());
    EXPECT_TRUE(writer2.Close());

    db::QuoteStore reader(mDatabase);
    auto loaded = reader.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                              MakeQuote(1).received_time);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 12U);
    for (std::size_t i = 0; i < loaded->size(); ++i) {
        EXPECT_EQ((*loaded)[i].seq, static_cast<std::int64_t>(i + 1));
        const auto want = std::to_string(i);
        EXPECT_EQ((*loaded)[i].bid, D(want.c_str()));
    }
}

TEST_F(QuoteStoreTest, ConcurrentFlushesAcrossConnectionsNeverCollideOnSeq) {
    constexpr std::size_t kWorkers = 4;
    constexpr std::size_t kFlushesPerWorker = 20;
    constexpr std::size_t kQuotesPerFlush = 3;

    std::vector<std::shared_ptr<db::Database>> dbs;
    dbs.reserve(kWorkers);
    for (std::size_t w = 0; w < kWorkers; ++w) {
        auto conn = kestrel::testing::ConnectTestDatabase();
        ASSERT_OK(conn);
        dbs.push_back(std::move(*conn));
    }

    std::barrier start_gate(static_cast<std::ptrdiff_t>(kWorkers));
    std::vector<std::thread> threads;
    std::vector<bool> ok(kWorkers, true);
    threads.reserve(kWorkers);

    for (std::size_t w = 0; w < kWorkers; ++w) {
        threads.emplace_back([&, w] {
            const auto make_batch = [&](std::size_t f) {
                std::vector<types::Quote> batch;
                batch.reserve(kQuotesPerFlush);
                for (std::size_t i = 0; i < kQuotesPerFlush; ++i) {
                    const auto ms = static_cast<std::int64_t>(
                        w * 1000 + f * 10 + i);
                    auto q = MakeQuote(ms);
                    const auto bid = std::to_string(w * 100 + i);
                    q.bid = D(bid.c_str());
                    batch.push_back(std::move(q));
                }
                return batch;
            };
            // Half the workers drive QuoteStore::Append directly, half drive
            // QuoteWriter::Push + Flush, each owning its own Database.
            if (w % 2 == 0) {
                db::QuoteStore store(dbs[w]);
                start_gate.arrive_and_wait();
                for (std::size_t f = 0; f < kFlushesPerWorker; ++f) {
                    if (!store.Append(make_batch(f))) {
                        ok[w] = false;
                        return;
                    }
                }
            } else {
                db::QuoteWriter writer(dbs[w], std::chrono::hours(1));
                start_gate.arrive_and_wait();
                for (std::size_t f = 0; f < kFlushesPerWorker; ++f) {
                    for (const auto& q : make_batch(f)) {
                        writer.Push(q);
                    }
                    if (!writer.Flush()) {
                        ok[w] = false;
                        return;
                    }
                }
                if (!writer.Close()) {
                    ok[w] = false;
                }
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    for (std::size_t w = 0; w < kWorkers; ++w) {
        EXPECT_TRUE(ok[w]) << "worker " << w;
    }

    db::QuoteStore reader(mDatabase);
    auto loaded = reader.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                              MakeQuote(10'000).received_time);
    ASSERT_OK(loaded);
    constexpr std::size_t kTotal =
        kWorkers * kFlushesPerWorker * kQuotesPerFlush;
    ASSERT_EQ(loaded->size(), kTotal);
    for (std::size_t i = 0; i < loaded->size(); ++i) {
        EXPECT_EQ((*loaded)[i].seq, static_cast<std::int64_t>(i + 1));
    }
    for (std::size_t off = 0; off < loaded->size(); off += kQuotesPerFlush) {
        const auto first_bid = (*loaded)[off].bid;
        ASSERT_TRUE(first_bid.has_value());
        for (std::size_t i = 1; i < kQuotesPerFlush; ++i) {
            const auto delta = std::to_string(i);
            EXPECT_EQ((*loaded)[off + i].bid, *first_bid + D(delta.c_str()));
        }
    }
}

TEST_F(QuoteStoreTest, ConcurrentMultiSymbolFlushesAcrossConnectionsSucceed) {
    auto db1 = kestrel::testing::ConnectTestDatabase();
    auto db2 = kestrel::testing::ConnectTestDatabase();
    ASSERT_OK(db1);
    ASSERT_OK(db2);

    db::QuoteStore store1(*db1);
    db::QuoteStore store2(*db2);

    constexpr std::int64_t kRounds = 25;
    std::barrier round_gate(2);
    bool ok1 = true;
    bool ok2 = true;

    const auto make_sym = [this](const char* sym, std::int64_t ms) {
        auto q = MakeQuote(ms);
        q.symbol = sym;
        return q;
    };

    std::thread t1([&] {
        for (std::int64_t r = 0; r < kRounds; ++r) {
            const std::vector<types::Quote> batch = {
                make_sym("SOL/USD", r * 2),
                make_sym("ETH/USD", r * 2),
                make_sym("BTC/USD", r * 2),
            };
            round_gate.arrive_and_wait();
            if (!store1.Append(batch)) {
                ok1 = false;
                break;
            }
        }
    });
    std::thread t2([&] {
        for (std::int64_t r = 0; r < kRounds; ++r) {
            const std::vector<types::Quote> batch = {
                make_sym("BTC/USD", r * 2 + 1),
                make_sym("ETH/USD", r * 2 + 1),
                make_sym("SOL/USD", r * 2 + 1),
            };
            round_gate.arrive_and_wait();
            if (!store2.Append(batch)) {
                ok2 = false;
                break;
            }
        }
    });
    t1.join();
    t2.join();
    ASSERT_TRUE(ok1);
    ASSERT_TRUE(ok2);

    db::QuoteStore reader(mDatabase);
    for (const char* sym : {"BTC/USD", "ETH/USD", "SOL/USD"}) {
        auto loaded = reader.Load(kVenue, sym, MakeQuote(0).received_time,
                                  MakeQuote(1000).received_time);
        ASSERT_OK(loaded);
        ASSERT_EQ(loaded->size(), static_cast<std::size_t>(kRounds * 2)) << sym;
        for (std::size_t i = 0; i < loaded->size(); ++i) {
            EXPECT_EQ((*loaded)[i].seq, static_cast<std::int64_t>(i + 1))
                << sym;
        }
    }
}

TEST_F(QuoteStoreTest, FailedAppendRollsBackCleanlyWithoutAdvancingSeqFloor) {
    auto db2 = kestrel::testing::ConnectTestDatabase();
    ASSERT_OK(db2);

    struct ReadOnlyGuard {
        std::shared_ptr<db::Database> db;
        ~ReadOnlyGuard() {
            if (db) {
                auto reset =
                    db->Query("SET default_transaction_read_only = off");
                EXPECT_TRUE(reset.has_value());
            }
        }
    } guard{*db2};

    db::QuoteStore store2(*db2);
    ASSERT_OK((*db2)->Query("SET default_transaction_read_only = on"));

    const std::vector<types::Quote> batch = {MakeQuote(0), MakeQuote(1)};
    EXPECT_FALSE(store2.Append(batch).has_value());

    // Connection must be back in PQTRANS_IDLE (not PQTRANS_INERROR) and must
    // have released its transaction advisory lock.
    ASSERT_OK((*db2)->Query("SELECT 1"));
    ASSERT_OK((*db2)->Query("SET default_transaction_read_only = off"));

    auto retried = store2.Append(batch);
    ASSERT_OK(retried);
    EXPECT_EQ(*retried, 2U);

    auto loaded = store2.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                              MakeQuote(10).received_time);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 2U);
    EXPECT_EQ((*loaded)[0].seq, 1);
    EXPECT_EQ((*loaded)[1].seq, 2);
}

TEST_F(QuoteStoreTest, MonotonicFloorHoldsWhenStoredRowsWereDropped) {
    db::QuoteStore store(mDatabase);
    const std::vector<types::Quote> first = {MakeQuote(0), MakeQuote(1),
                                             MakeQuote(2)};
    ASSERT_OK(store.Append(first));
    ASSERT_OK(
        mDatabase->Query("DELETE FROM quotes WHERE venue = $1", {kVenue}));

    const std::vector<types::Quote> after_drop = {MakeQuote(10), MakeQuote(11)};
    ASSERT_OK(store.Append(after_drop));

    auto loaded = store.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                             MakeQuote(20).received_time);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 2U);
    EXPECT_EQ((*loaded)[0].seq, 4);
    EXPECT_EQ((*loaded)[1].seq, 5);
}

TEST_F(QuoteStoreTest, PrimedWriterContinuesPastPeerQuotesAcrossWeekendGap) {
    auto db2 = kestrel::testing::ConnectTestDatabase();
    ASSERT_OK(db2);

    db::QuoteWriter writer1(mDatabase, std::chrono::hours(1));
    db::QuoteWriter writer2(*db2, std::chrono::hours(1));
    ASSERT_OK(writer1.Prime(kVenue, {"BTC/USD"}));
    ASSERT_OK(writer2.Prime(kVenue, {"BTC/USD"}));

    writer2.Push(MakeQuote(0));
    writer2.Push(MakeQuote(1));
    ASSERT_TRUE(writer2.Flush());

    writer1.Push(MakeQuote(2));
    writer1.Push(MakeQuote(3));
    writer1.Push(MakeQuote(4));
    ASSERT_TRUE(writer1.Flush());

    constexpr std::int64_t kThreeDaysMs = 72LL * 3600 * 1000;
    writer2.Push(MakeQuote(kThreeDaysMs));
    writer2.Push(MakeQuote(kThreeDaysMs + 1));
    ASSERT_TRUE(writer2.Flush());

    EXPECT_TRUE(writer1.Close());
    EXPECT_TRUE(writer2.Close());

    db::QuoteStore reader(mDatabase);
    auto loaded = reader.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                              MakeQuote(kThreeDaysMs + 10).received_time);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 7U);
    for (std::size_t i = 0; i < loaded->size(); ++i) {
        EXPECT_EQ((*loaded)[i].seq, static_cast<std::int64_t>(i + 1));
    }
}

TEST_F(QuoteStoreTest, DelayedBatchOverOneHourBehindDoesNotDuplicateSeq) {
    auto db2 = kestrel::testing::ConnectTestDatabase();
    ASSERT_OK(db2);

    db::QuoteWriter writer1(mDatabase, std::chrono::hours(1));
    db::QuoteWriter writer2(*db2, std::chrono::hours(1));

    // mBaseMs is 2023-11-14T22:13:20Z, so +2 h crosses UTC midnight into
    // 2023-11-15T00:13:20Z.
    constexpr std::int64_t kTwoHoursMs = 2LL * 3600 * 1000;
    auto q1 = MakeQuote(kTwoHoursMs);
    q1.bid = D("101");
    writer1.Push(q1);
    ASSERT_TRUE(writer1.Flush());

    auto q2_delayed = MakeQuote(0);
    q2_delayed.bid = D("102");
    writer2.Push(q2_delayed);
    ASSERT_TRUE(writer2.Flush());

    auto q3 = MakeQuote(kTwoHoursMs + 1);
    q3.bid = D("103");
    writer1.Push(q3);
    ASSERT_TRUE(writer1.Flush());

    EXPECT_TRUE(writer1.Close());
    EXPECT_TRUE(writer2.Close());

    db::QuoteStore reader(mDatabase);
    auto loaded = reader.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                              MakeQuote(kTwoHoursMs + 10).received_time);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 3U);
    EXPECT_EQ((*loaded)[0].seq, 1);
    EXPECT_EQ((*loaded)[0].bid, D("101"));
    EXPECT_EQ((*loaded)[1].seq, 2);
    EXPECT_EQ((*loaded)[1].bid, D("102"));
    EXPECT_EQ((*loaded)[2].seq, 3);
    EXPECT_EQ((*loaded)[2].bid, D("103"));
}

class CompressedQuoteStoreTest : public QuoteStoreTest {
   protected:
    void SetUp() override {
        QuoteStoreTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) {
            return;
        }
        auto license = mDatabase->Query(
            "SELECT current_setting('timescaledb.license', true)");
        ASSERT_OK(license);
        if (license->empty() || license->front().empty() ||
            license->front().front() != "timescale") {
            GTEST_SKIP() << "TimescaleDB's Apache build has no compression";
        }
        auto ver = mDatabase->Query(
            "SELECT split_part(extversion, '.', 1)::int * 100 + "
            "NULLIF(regexp_replace(split_part(extversion, '.', 2), "
            "'[^0-9].*$', ''), '')::int "
            "FROM pg_extension WHERE extname = 'timescaledb'");
        ASSERT_OK(ver);
        if (ver->empty() || ver->front().empty() || !ver->front().front() ||
            std::stoi(*ver->front().front()) < 211) {
            GTEST_SKIP()
                << "TimescaleDB < 2.11 cannot upsert compressed chunks";
        }
        ASSERT_OK(
            mDatabase->Query("DELETE FROM bars WHERE venue = $1", {kVenue}));
    }

    void TearDown() override {
        if (mDatabase) {
            if (!IsSkipped() && !mChunkIso.empty()) {
                DecompressTestChunk(mChunkTable, mChunkIso);
            }
            (void)mDatabase->Query("DELETE FROM bars WHERE venue = $1",
                                   {kVenue});
        }
        QuoteStoreTest::TearDown();
    }

    void UseDedicatedChunk(const char* table, const char* iso,
                           std::int64_t epoch_ms) {
        mChunkTable = table;
        mChunkIso = iso;
        mBaseMs = epoch_ms;
        DecompressTestChunk(mChunkTable, mChunkIso);
    }

    void CompressTestChunk(const char* table) {
        auto compressed = mDatabase->Query(
            "SELECT compress_chunk(format('%I.%I', chunk_schema, chunk_name)"
            "::regclass, if_not_compressed => true) "
            "FROM timescaledb_information.chunks "
            "WHERE hypertable_schema = current_schema() "
            "AND hypertable_name = $1 "
            "AND range_start <= $2::timestamptz "
            "AND range_end > $2::timestamptz",
            {table, mChunkIso});
        ASSERT_OK(compressed);
        ASSERT_EQ(compressed->size(), 1U) << table;
    }

    void DecompressTestChunk(const std::string& table, const std::string& iso) {
        (void)mDatabase->Query(
            "SELECT decompress_chunk(format('%I.%I', chunk_schema, chunk_name)"
            "::regclass, if_compressed => true) "
            "FROM timescaledb_information.chunks "
            "WHERE hypertable_schema = current_schema() "
            "AND hypertable_name = $1 "
            "AND range_start <= $2::timestamptz "
            "AND range_end > $2::timestamptz",
            {table, iso});
    }

    std::string mChunkTable;
    std::string mChunkIso;
};

TEST_F(CompressedQuoteStoreTest, CompressionIsOnForTheHypertables) {
    for (const char* table : {"quotes", "market_trades", "bars"}) {
        auto rows = mDatabase->Query(
            "SELECT h.compression_enabled, count(j.job_id) FROM "
            "timescaledb_information.hypertables h LEFT JOIN "
            "timescaledb_information.jobs j ON j.hypertable_schema = "
            "h.hypertable_schema AND j.hypertable_name = "
            "h.hypertable_name AND j.proc_name = 'policy_compression' WHERE "
            "h.hypertable_schema = current_schema() AND h.hypertable_name = $1 "
            "GROUP BY h.compression_enabled",
            {table});
        ASSERT_OK(rows);
        ASSERT_EQ(rows->size(), 1U) << table;
        EXPECT_EQ((*rows)[0][0], "t") << table;
        EXPECT_EQ((*rows)[0][1], "1") << table;
    }
}

TEST_F(CompressedQuoteStoreTest, CompressedQuotesLoadAndSkipRepeats) {
    // Dedicated 2015-06-01 chunk so parallel tests never touch this chunk.
    UseDedicatedChunk("quotes", "2015-06-01T00:00:00Z", 1'433'116'800'000);
    db::QuoteStore store(mDatabase);
    std::vector<types::Quote> first;
    for (int i = 0; i < 3; ++i) {
        first.push_back(MakeQuote(i));
    }
    ASSERT_OK(store.Save(first));
    CompressTestChunk("quotes");
    if (HasFatalFailure()) {
        return;
    }

    auto again = first;
    again.push_back(MakeQuote(3));
    auto resaved = store.Save(again);
    ASSERT_OK(resaved);
    EXPECT_EQ(*resaved, 1U);  // only the new one, into a compressed chunk
    auto last = store.LastSeq(kVenue, "BTC/USD");
    ASSERT_OK(last);
    EXPECT_EQ(*last, MakeQuote(3).seq);
    auto loaded = store.Load(kVenue, "BTC/USD", MakeQuote(0).received_time,
                             MakeQuote(10).received_time);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 4U);
    EXPECT_EQ((*loaded)[0].bid, D("100.10"));
    EXPECT_EQ((*loaded)[3].seq, MakeQuote(3).seq);
}

TEST_F(CompressedQuoteStoreTest, CompressedBarsUpsertAndLoad) {
    // Dedicated 2016-06-01 chunk so parallel tests never touch this chunk.
    UseDedicatedChunk("bars", "2016-06-01T00:00:00Z", 1'464'739'200'000);
    db::BarStore store(mDatabase);
    const auto t0 = MakeQuote(0).received_time;
    const auto t1 = t0 + std::chrono::minutes(1);
    const types::Bar first{t0, D("100"), D("105"), D("99"), D("102"), D("10")};
    ASSERT_OK(store.Save(kVenue, "BTC/USD", types::Timeframe::kM1,
                         std::span{&first, 1}));
    CompressTestChunk("bars");
    if (HasFatalFailure()) {
        return;
    }

    const std::vector<types::Bar> updated = {
        {t0, D("100"), D("106"), D("99"), D("104"), D("12")},
        {t1, D("104"), D("107"), D("103"), D("105"), D("8")},
    };
    auto saved = store.Save(kVenue, "BTC/USD", types::Timeframe::kM1, updated);
    ASSERT_OK(saved);
    EXPECT_EQ(*saved, 2U);
    auto loaded = store.Load(kVenue, "BTC/USD", types::Timeframe::kM1, t0,
                             t1 + std::chrono::minutes(1));
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 2U);
    EXPECT_EQ((*loaded)[0].close, D("104"));
    EXPECT_EQ((*loaded)[0].volume, D("12"));
    EXPECT_EQ((*loaded)[1].close, D("105"));
}

TEST_F(CompressedQuoteStoreTest,
       AppendContinuesWithoutUnpackingCompressedChunk) {
    // Dedicated 2015-07-01 chunk inside [2015, 2017).
    UseDedicatedChunk("quotes", "2015-07-01T00:00:00Z", 1'435'708'800'000);
    db::QuoteStore store1(mDatabase);
    const std::vector<types::Quote> old_rows = {MakeQuote(0), MakeQuote(1),
                                                MakeQuote(2)};
    ASSERT_OK(store1.Save(old_rows));
    CompressTestChunk("quotes");
    if (HasFatalFailure()) {
        return;
    }

    constexpr std::int64_t kFourDaysMs = 4LL * 24 * 3600 * 1000;
    db::QuoteStore fresh1(mDatabase);
    ASSERT_OK(fresh1.Append(std::vector<types::Quote>{MakeQuote(kFourDaysMs)}));

    auto db2 = kestrel::testing::ConnectTestDatabase();
    ASSERT_OK(db2);
    db::QuoteStore fresh2(*db2);
    ASSERT_OK(
        fresh2.Append(std::vector<types::Quote>{MakeQuote(kFourDaysMs + 1)}));

    auto chunks = mDatabase->Query(
        "SELECT chunk_name, is_compressed FROM timescaledb_information.chunks "
        "WHERE hypertable_schema = current_schema() "
        "AND hypertable_name = 'quotes' "
        "AND range_start <= $1::timestamptz AND range_end > $1::timestamptz",
        {mChunkIso});
    ASSERT_OK(chunks);
    ASSERT_EQ(chunks->size(), 1U);
    ASSERT_GE((*chunks)[0].size(), 2U);
    const std::string compressed_name = (*chunks)[0][0].value_or("");
    ASSERT_FALSE(compressed_name.empty());
    EXPECT_EQ((*chunks)[0][1], "t");

    auto plan = mDatabase->Query(
        "EXPLAIN (COSTS OFF) SELECT COALESCE(MAX(seq), 0) FROM quotes "
        "WHERE venue = $1 AND symbol = $2 "
        "AND received_time >= $3::timestamptz "
        "AND received_time <= $4::timestamptz",
        {kVenue, "BTC/USD", "2015-07-04T00:00:00.000Z",
         "2015-07-05T00:00:00.001Z"});
    ASSERT_OK(plan);
    std::string plan_text;
    for (const auto& row : *plan) {
        if (!row.empty() && row[0]) {
            plan_text += *row[0];
            plan_text += '\n';
        }
    }
    EXPECT_EQ(plan_text.find("DecompressChunk"), std::string::npos)
        << plan_text;
    EXPECT_EQ(plan_text.find(compressed_name), std::string::npos)
        << plan_text;

    auto loaded = fresh1.Load(kVenue, "BTC/USD",
                              MakeQuote(kFourDaysMs).received_time,
                              MakeQuote(kFourDaysMs + 10).received_time);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 2U);
    EXPECT_EQ((*loaded)[0].seq, 4);
    EXPECT_EQ((*loaded)[1].seq, 5);
}

}  // namespace
