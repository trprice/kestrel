// Creates spdlog's default logger on the main thread before any test runs.
// Otherwise a test whose first log line comes from a worker thread creates
// it there while another thread logs; with a prebuilt (uninstrumented)
// spdlog, as in the CI image, ThreadSanitizer cannot see the synchronization
// inside the library and reports a data race. The app logs on its main
// thread before starting any.
#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <cstdio>

#include "db_fixture.hpp"

namespace {

// Prints a loud notice when KESTREL_TEST_DBNAME is unset so a green local run
// never silently looks as though the PostgreSQL/TimescaleDB stores ran.
class DatabaseSkipNoticeListener final
    : public ::testing::EmptyTestEventListener {
   public:
    void OnTestProgramStart(const ::testing::UnitTest&) override {
        if (!kestrel::testing::DatabaseConfigured()) {
            std::fprintf(
                stderr,
                "\n[WARNING] KESTREL_TEST_DBNAME is not set: PostgreSQL / "
                "TimescaleDB integration tests will be SKIPPED (see "
                "docs/testing.md).\n\n");
            std::fflush(stderr);
        }
    }

    void OnTestProgramEnd(const ::testing::UnitTest& unit_test) override {
        if (!kestrel::testing::DatabaseConfigured() &&
            unit_test.skipped_test_count() > 0) {
            std::fprintf(
                stderr,
                "\n============================================================"
                "============\n"
                "WARNING: %d database integration test(s) were SKIPPED "
                "because\n"
                "KESTREL_TEST_DBNAME is not set. Run inside Docker or set\n"
                "KESTREL_TEST_DBNAME=<db>_test to exercise the database "
                "stores.\n"
                "=============================================================="
                "==========\n",
                unit_test.skipped_test_count());
            std::fflush(stderr);
        }
    }
};

[[maybe_unused]] const bool kTestSetupRegistered = [] {
    (void)spdlog::default_logger();
    ::testing::UnitTest::GetInstance()->listeners().Append(
        new DatabaseSkipNoticeListener());
    return true;
}();

}  // namespace
