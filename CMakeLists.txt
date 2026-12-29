cmake_minimum_required(VERSION 3.25)
project(Kestrel VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(KESTREL_BUILD_APP "Build the kestrel_app executable" ON)
option(KESTREL_BUILD_TESTS "Build the kestrel_tests target" ON)
option(KESTREL_WERROR "Treat compiler warnings as errors (CI turns it on)" OFF)

# Sanitizers: -DKESTREL_SANITIZE=address | undefined | address,undefined |
# thread. Applied to everything built here, dependencies fetched with
# FetchContent included. Use a separate build directory for each setting;
# AddressSanitizer and ThreadSanitizer cannot be combined.
set(KESTREL_SANITIZE "" CACHE STRING
  "Sanitizers to build with: address, undefined, address,undefined or thread")
if(KESTREL_SANITIZE)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "KESTREL_SANITIZE needs GCC or Clang.")
  endif()
  string(REPLACE ";" "," _kestrel_sanitize "${KESTREL_SANITIZE}")
  if(_kestrel_sanitize MATCHES "thread" AND _kestrel_sanitize MATCHES "address")
    message(FATAL_ERROR "thread cannot be combined with address.")
  endif()
  if(NOT _kestrel_sanitize MATCHES "^(address|undefined|address,undefined|undefined,address|thread)$")
    message(FATAL_ERROR
      "KESTREL_SANITIZE='${KESTREL_SANITIZE}': use address, undefined, address,undefined or thread.")
  endif()
  message(STATUS "Sanitizers: ${_kestrel_sanitize}")
  add_compile_options(-fsanitize=${_kestrel_sanitize} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${_kestrel_sanitize})
  if(_kestrel_sanitize MATCHES "undefined")
    # Report a finding as a failure instead of printing and carrying on.
    add_compile_options(-fno-sanitize-recover=undefined)
  endif()
endif()

# std::expected is mandatory (GCC 12+, Clang 16+, MSVC 17.3+).
include(CheckCXXSourceCompiles)
check_cxx_source_compiles("
  #include <expected>
  int main() { std::expected<int, int> e = 1; return *e - 1; }
" KESTREL_HAS_STD_EXPECTED)
if(NOT KESTREL_HAS_STD_EXPECTED)
  message(FATAL_ERROR
    "Kestrel needs a compiler with std::expected (GCC 12+, Clang 16+, MSVC 17.3+).")
endif()

include(cmake/KestrelDependencies.cmake)

add_library(kestrel
  src/types/decimal.cpp
  src/types/error.cpp
  src/types/time.cpp
  src/types/symbol.cpp
  src/types/timeframe.cpp
  src/types/market.cpp
  src/types/market_hours.cpp
  src/net/alerts.cpp
  src/util/hmac.cpp
  src/util/notice.cpp
  src/util/json.cpp
  src/util/rate_limiter.cpp
  src/util/url.cpp
  src/util/retry.cpp
  src/net/cpr_http_client.cpp
  src/net/timed_http_client.cpp
  src/data/symbols.cpp
  src/data/kraken_data_source.cpp
  src/data/kraken_quote_stream.cpp
  src/data/kraken_bar_stream.cpp
  src/data/schwab_auth.cpp
  src/data/schwab_data_source.cpp
  src/data/schwab_screener.cpp
  src/data/schwab_streamer.cpp
  src/data/recent_bars.cpp
  src/data/feed_watch.cpp
  src/data/binanceus_data_source.cpp
  src/data/binanceus_errors.cpp
  src/data/binanceus_ws_host.cpp
  src/data/binanceus_quote_stream.cpp
  src/data/binanceus_bar_stream.cpp
  src/data/databento_client.cpp
  src/data/databento_data_source.cpp
  src/data/ibkr_protocol.cpp
  src/data/ibkr_session.cpp
  src/data/ibkr_data_source.cpp
  src/db/database.cpp
  src/db/migrations.cpp
  src/db/bar_store.cpp
  src/db/quote_store.cpp
  src/db/account_fill_store.cpp
  src/db/paper_account_store.cpp
  src/db/screen_store.cpp
  src/db/databento_import_store.cpp
  src/db/market_trade_store.cpp
  src/db/strategy_state_store.cpp
  src/db/trade_store.cpp
  src/db/run_report.cpp
  src/reporting/run_report.cpp
  src/trading/order_latency.cpp
  src/trading/order_rules.cpp
  src/trading/order_recovery.cpp
  src/trading/pnl_tracker.cpp
  src/trading/risk_gate.cpp
  src/trading/session_gated_venue.cpp
  src/trading/paper_trading_venue.cpp
  src/trading/kraken_trading_venue.cpp
  src/trading/schwab_trading_venue.cpp
  src/trading/binanceus_api.cpp
  src/trading/binanceus_trading_venue.cpp
  src/backtest/replay_data_source.cpp
  src/backtest/backtest.cpp
  src/backtest/summary.cpp
  src/backtest/random_entries.cpp
  src/backtest/sweep.cpp
  src/strategy/log_context.cpp
  src/strategy/runner.cpp
  src/strategy/run_recorder.cpp
  src/strategy/ma_crossover.cpp
  src/strategy/mean_reversion.cpp
  src/strategy/momentum_rotation.cpp
  src/strategy/spot_book.cpp
  src/strategy/squeeze_breakout.cpp
  src/strategy/noise_breakout.cpp
  src/strategy/trend_ensemble.cpp
  src/strategy/orders.cpp
  src/strategy/position_sizing.cpp
  src/strategy/single_order_position.cpp
  src/strategy/patterns.cpp
  src/strategy/breakout.cpp
  src/strategy/market_maker.cpp
  src/config/configuration.cpp
  src/config/schwab_token_store.cpp
  src/factory.cpp
)
add_library(kestrel::kestrel ALIAS kestrel)
target_include_directories(kestrel PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(kestrel PUBLIC
  nlohmann_json::nlohmann_json
  spdlog::spdlog
  tomlplusplus::tomlplusplus
  cpr::cpr
  ixwebsocket::ixwebsocket
  OpenSSL::Crypto
  OpenSSL::SSL
  PostgreSQL::PostgreSQL)
# The same warnings for the library, kestrel_app and the tests.
set(KESTREL_WARNINGS
  $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic>
  $<$<CXX_COMPILER_ID:MSVC>:/W4>)
if(KESTREL_WERROR)
  list(APPEND KESTREL_WARNINGS
    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Werror>
    $<$<CXX_COMPILER_ID:MSVC>:/WX>)
endif()
target_compile_options(kestrel PRIVATE ${KESTREL_WARNINGS})

if(KESTREL_BUILD_APP)
  add_executable(kestrel_app
    app/main.cpp
    app/common.cpp
    app/commands/init_db.cpp
    app/commands/account.cpp
    app/commands/bars.cpp
    app/commands/order.cpp
    app/commands/stream_quotes.cpp
    app/commands/stream_bars.cpp
    app/commands/run.cpp
    app/commands/backtest.cpp
    app/commands/trades.cpp
    app/commands/authorize.cpp
    app/commands/databento.cpp
    app/commands/alerts.cpp
    app/commands/report.cpp
    app/commands/screen.cpp
  )
  target_include_directories(kestrel_app PRIVATE app)
  target_link_libraries(kestrel_app PRIVATE kestrel::kestrel CLI11::CLI11)
  target_compile_options(kestrel_app PRIVATE ${KESTREL_WARNINGS})

  # How the command line refuses bad input: the exit code and the message.
  # 105 (bad value) and 106 (missing argument) are CLI11's own usage-error
  # codes; 2 (bad range) and 1 (failure) are ours.
  if(KESTREL_BUILD_TESTS)
    enable_testing()
    set(_good ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/cli_backtest.toml)
    set(_multi ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/cli_multi_backtest.toml)
    set(_multi_live ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/cli_multi_live_no_risk.toml)
    set(_mm ${CMAKE_CURRENT_SOURCE_DIR}/config/binanceus-zec-marketmaker.example.toml)
    set(_live ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/cli_live_no_risk.toml)
    set(_databento ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/cli_databento.toml)
    # name | config | exit code | message | arguments (comma-separated)
    set(_cli_cases
      "no_subcommand|${_good}|106|A subcommand is required|"
      "unknown_timeframe|${_good}|105|unknown timeframe|bars,7x,3"
      "calendar_timeframe|${_good}|105|has no fixed length|bars,1M,3"
      "zero_count|${_good}|105|not in range|bars,1h,0"
      "account_zero_days|${_good}|105|not in range|account,--days,0"
      "account_store_paper|${_good}|2|a paper venue has no history|account,--store"
      "account_backfill_wrong_provider|${_databento}|2|provider = \"binanceus\"|account,--backfill-orders"
      "account_backfill_paper|${_good}|2|a paper venue has no history|account,--backfill-orders"
      "account_backfill_no_db|${_live}|1|no [database]|account,--backfill-orders"
      "account_check_run_zero|${_good}|105|not in range|account,--check-run,0"
      "account_check_run_no_db|${_good}|1|no [database]|account,--check-run,1"
      "account_check_run_store_paper|${_good}|2|a paper venue has no history|account,--store,--check-run,1"
      "account_check_run_backfill_wrong_provider|${_databento}|2|provider = \"binanceus\"|account,--backfill-orders,--check-run,1"
      "account_check_run_backfill_paper|${_good}|2|a paper venue has no history|account,--backfill-orders,--check-run,1"
      "account_check_run_backfill_no_db|${_live}|1|no [database]|account,--backfill-orders,--check-run,1"
      "order_needs_test_or_confirm|${_good}|2|exactly one of --test|order,buy,ZEC/USDT,0.01"
      "order_both_flags|${_good}|2|exactly one of --test|order,buy,ZEC/USDT,0.01,--test,--confirm"
      "order_paper|${_good}|2|needs mode|order,buy,ZEC/USDT,0.01,--test"
      "order_bad_side|${_good}|105|not in|order,hold,ZEC/USDT,0.01,--test"
      "cancel_needs_confirm|${_good}|2|add --confirm|cancel,123"
      "cancel_id_or_all|${_good}|2|an order ID or --all|cancel,--confirm"
      "negative_seconds|${_good}|105|not in range|stream,-1"
      "backtest_needs_range|${_good}|106|--from is required|backtest,ma_crossover"
      "backtest_bad_date|${_good}|105|invalid ISO-8601 timestamp|backtest,ma_crossover,--from,soon,--to,2026-01-01"
      "backtest_backwards_range|${_good}|2|must be after its start|backtest,ma_crossover,--from,2026-02-01,--to,2026-01-01"
      "backtest_unknown_strategy|${_good}|1|unknown strategy|backtest,nope,--from,2026-01-01,--to,2026-02-01"
      "backtest_equity_csv_unwritable|${_good}|2|cannot write|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--equity-csv,/nonexistent/equity.csv"
      "backtest_equity_interval_calendar|${_good}|105|no fixed length|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--equity-csv,/tmp/x.csv,--equity-interval,1M"
      "backtest_equity_interval_needs_csv|${_good}|107|requires --equity-csv|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--equity-interval,1h"
      "backtest_fill_delay_needs_timeframe|${_good}|107|requires --fill-timeframe|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--fill-delay,15m"
      "backtest_fill_delay_calendar|${_good}|105|no fixed length|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--fill-timeframe,15m,--fill-delay,1M"
      "backtest_fill_delay_at_close|${_good}|2|contradict each other|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--fill-timeframe,15m,--fill-delay,30m,--fill-at-close"
      "backtest_fill_delay_non_multiple|${_good}|2|whole number of 3m bars|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--fill-timeframe,3m,--fill-delay,5m"
      "backtest_fill_delay_not_shorter|${_good}|2|shorter than the strategy|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--fill-timeframe,30m,--fill-delay,1h"
      "backtest_fill_timeframe_quotes|${_mm}|2|strategy that takes quotes|backtest,market_maker,--from,2026-01-01,--to,2026-02-01,--fill-timeframe,1m"
      "backtest_bars_from_database_needs_one|${_good}|1|--bars-from-database: no database|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--bars-from-database"
      "backtest_keep_flagged_bars_accepted|${_good}|1|--bars-from-database: no database|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--bars-from-database,--keep-flagged-bars"
      "backtest_random_entries_unsupported|${_mm}|2|has no random-entry mode|backtest,market_maker,--from,2026-01-01,--to,2026-02-01,--random-entries,10"
      "backtest_random_entries_zero|${_good}|105|not in range|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--random-entries,0"
      "backtest_seed_needs_random_entries|${_good}|107|requires --random-entries|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--seed,3"
      "backtest_sweep_with_random_entries|${_good}|2|cannot be combined with --random-entries|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--sweep,fast_period=5%2C10,--random-entries,10"
      "backtest_sweep_with_equity_csv|${_good}|2|cannot be combined with --equity-csv|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--sweep,fast_period=5%2C10,--equity-csv,/tmp/kestrel_unused.csv"
      "backtest_walk_forward_needs_sweep|${_good}|2|requires --sweep|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--walk-forward,1d:1d"
      "backtest_walk_forward_bad_spec|${_good}|2|must be <train>:<test>|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--sweep,fast_period=5%2C10,--walk-forward,1d"
      "backtest_walk_forward_calendar|${_good}|2|no fixed length|backtest,ma_crossover,--from,2026-01-01,--to,2026-06-01,--sweep,fast_period=5%2C10,--walk-forward,1M:7d"
      "backtest_walk_forward_too_short|${_good}|2|shorter than one train + test|backtest,ma_crossover,--from,2026-01-01,--to,2026-01-05,--sweep,fast_period=5%2C10,--walk-forward,3d:3d"
      "backtest_sweep_bad_syntax|${_good}|2|must be key=v1,v2|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--sweep,fast_period"
      "backtest_sweep_duplicate_key|${_good}|2|duplicate --sweep parameter|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--sweep,fast_period=5%2C10,--sweep,fast_period=8%2C12"
      "backtest_sweep_unknown_param|${_good}|2|unknown parameter 'nope'|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--sweep,nope=1%2C2"
      "backtest_sweep_invalid_combo|${_good}|2|fast_period=15, slow_period=10|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01,--sweep,fast_period=5%2C15,--sweep,slow_period=10%2C20"
      "backtest_sweep_before_strategy|${_good}|2|must be after its start|backtest,--sweep,fast_period=5%2C10,ma_crossover,--from,2026-02-01,--to,2026-01-01"
      "backtest_sweep_unknown_strategy|${_good}|1|unknown strategy|backtest,nope,--from,2026-01-01,--to,2026-02-01,--sweep,fast_period=5%2C10"
      "run_live_without_risk|${_live}|1|live mode needs a [risk]|run,ma_crossover"
      "run_needs_strategy|${_good}|2|strategy name is required|run"
      "run_multi_with_strategy|${_multi}|2|cannot be combined with [[strategies]]|run,ma_crossover"
      "backtest_needs_strategy|${_good}|2|strategy name is required|backtest,--from,2026-01-01,--to,2026-02-01"
      "backtest_sweep_needs_strategy|${_good}|2|strategy name is required|backtest,--from,2026-01-01,--to,2026-02-01,--sweep,fast_period=5%2C10"
      "backtest_multi_with_strategy|${_multi}|2|cannot be combined with [[strategies]]|backtest,ma_crossover,--from,2026-01-01,--to,2026-02-01"
      "backtest_multi_with_sweep|${_multi}|2|--sweep cannot be combined with [[strategies]]|backtest,--from,2026-01-01,--to,2026-02-01,--sweep,fast_period=5%2C10"
      "backtest_multi_with_walk_forward|${_multi}|2|--walk-forward cannot be combined with [[strategies]]|backtest,--from,2026-01-01,--to,2026-02-01,--walk-forward,1d:1d"
      "backtest_multi_with_random_entries|${_multi}|2|--random-entries cannot be combined with [[strategies]]|backtest,--from,2026-01-01,--to,2026-02-01,--random-entries,10"
      "backtest_multi_equity_csv_unwritable|${_multi}|2|cannot write|backtest,--from,2026-01-01,--to,2026-02-01,--equity-csv,/nonexistent/equity.csv"
      "backtest_multi_fill_timeframe_quotes|${_multi_live}|2|strategy that takes quotes|backtest,--from,2026-01-01,--to,2026-02-01,--fill-timeframe,1m"
      "run_multi_live_without_risk|${_multi_live}|1|live mode needs a [risk]|run"
      "alert_no_discord|${_good}|1|no Discord webhook|alert"
      "alert_heartbeat_no_slug|${_good}|1|set heartbeat_slug|alert,--heartbeat"
      "report_no_database|${_good}|1|no [database]|report"
      "report_post_no_webhook|${_good}|1|no report webhook|report,--post"
      "screen_wrong_provider|${_good}|2|needs provider = \"schwab\"|screen"
      "screen_bad_index|${_good}|105|unknown movers index|screen,--index,FTSE"
      "screen_bad_sort|${_good}|105|unknown movers sort|screen,--sort,sideways"
      "screen_bad_frequency|${_good}|105|not in|screen,--frequency,2"
      "screen_negative_price|${_good}|105|must not be negative|screen,--min-price=-1"
      "screen_bad_price|${_good}|105|not a number|screen,--min-price,cheap"
      "screen_negative_spread|${_good}|105|--max-spread-bps|screen,--max-spread-bps=-5"
      "screen_no_movers_needs_symbol|${_good}|105|needs a symbol|screen,--no-movers"
      "screen_nan_volume|${_good}|105|must be a finite number|screen,--min-avg-volume,nan"
      "screen_bad_limit|${_good}|105|not a number|screen,--min-rel-volume,2x"
      "screen_hex_limit|${_good}|105|not a number|screen,--min-rel-volume,0x10"
      "screen_blank_symbols|${_good}|105|none is left|screen,--no-movers,--symbol= %2C "
      "screen_empty_symbol_file|${_good}|105|none is left|screen,--no-movers,--symbol-file,${CMAKE_CURRENT_SOURCE_DIR}/tests/data/screen_comments_only.txt"
      "screen_missing_symbol_file|${_good}|105|--symbol-file|screen,--symbol-file,/nonexistent/watchlist.txt"
      "screen_bad_direction|${_good}|105|unknown direction|screen,--direction,sideways"
      "screen_bad_order|${_good}|105|unknown order|screen,--order,price"
      "screen_bad_format|${_good}|105|not in|screen,--format,json"
      "screen_negative_limit|${_good}|104|Could not convert: --limit|screen,--limit=-1"
      "screen_negative_gap|${_good}|105|must not be negative|screen,--min-gap=-2"
      "screen_plus_gap_accepted|${_good}|2|needs provider|screen,--min-gap,+2"
      "screen_plus_minus_gap|${_good}|105|must not be negative|screen,--min-gap=+-2"
      "screen_symbol_file_wrong_provider|${_good}|2|needs provider|screen,--no-movers,--symbol-file,${CMAKE_CURRENT_SOURCE_DIR}/tests/data/screen_watchlist.txt"
      "databento_wrong_provider|${_good}|2|provider = \"databento\"|databento,--schema,ohlcv-1m,--file,/tmp/x.csv"
      "databento_bad_schema|${_databento}|105|unknown Databento schema|databento,--schema,mbo,--file,/tmp/x.csv"
      "databento_needs_cost_guard|${_databento}|2|--dry-run|databento,--schema,ohlcv-1m,--from,2025-01-02,--to,2025-01-03"
      "databento_both_cost_flags|${_databento}|2|exactly one of --dry-run|databento,--schema,ohlcv-1m,--from,2025-01-02,--to,2025-01-03,--dry-run,--max-cost,1.00,--store"
      "databento_http_needs_store|${_databento}|2|must pass --store|databento,--schema,ohlcv-1m,--from,2025-01-02,--to,2025-01-03,--max-cost,1.00"
      "databento_zst_file|${_databento}|2|uncompressed CSV|databento,--schema,bbo-1s,--file,batch.csv.zst"
      "databento_bad_rollup|${_databento}|2|schema ohlcv-1m|databento,--schema,bbo-1s,--file,/tmp/x.csv,--rollup,5m"
      "databento_force_dry_run_no_db|${_databento}|1|API key|databento,--schema,ohlcv-1m,--from,2025-01-02,--to,2025-01-03,--force,--dry-run")
    foreach(_case IN LISTS _cli_cases)
      string(REPLACE "|" ";" _fields "${_case}")
      list(GET _fields 0 _name)
      list(GET _fields 1 _config)
      list(GET _fields 2 _rc)
      list(GET _fields 3 _msg)
      list(GET _fields 4 _args)
      string(REPLACE "," ";" _args "${_args}")
      string(REPLACE "%2C" "," _args "${_args}")
      add_test(NAME cli_${_name}
        COMMAND ${CMAKE_COMMAND}
          -DAPP=$<TARGET_FILE:kestrel_app>
          "-DARGS=--config;${_config};${_args}"
          -DEXPECT_RC=${_rc}
          "-DEXPECT_MSG=${_msg}"
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_check.cmake)
    endforeach()
  endif()
endif()

if(KESTREL_BUILD_TESTS)
  enable_testing()
  add_executable(kestrel_tests
    tests/decimal_test.cpp
    tests/symbol_test.cpp
    tests/time_test.cpp
    tests/timeframe_test.cpp
    tests/market_hours_test.cpp
    tests/recent_bars_test.cpp
    tests/feed_watch_test.cpp
    tests/runner_health_test.cpp
    tests/patterns_test.cpp
    tests/breakout_test.cpp
    tests/util_test.cpp
    tests/alerts_test.cpp
    tests/kraken_data_source_test.cpp
    tests/kraken_bar_stream_test.cpp
    tests/binanceus_ws_host_test.cpp
    tests/binanceus_data_source_test.cpp
    tests/binanceus_bar_stream_test.cpp
    tests/databento_test.cpp
    tests/ibkr_protocol_test.cpp
    tests/ibkr_data_source_test.cpp
    tests/bar_store_test.cpp
    tests/quote_store_test.cpp
    tests/account_fill_store_test.cpp
    tests/market_trade_store_test.cpp
    tests/strategy_state_store_test.cpp
    tests/trade_store_test.cpp
    tests/screen_store_test.cpp
    tests/fixture_data_test.cpp
    tests/paper_trading_venue_test.cpp
    tests/paper_account_test.cpp
    tests/pnl_tracker_test.cpp
    tests/timed_http_client_test.cpp
    tests/cpr_http_client_test.cpp
    tests/schwab_auth_test.cpp
    tests/schwab_data_source_test.cpp
    tests/schwab_screener_test.cpp
    tests/schwab_streamer_test.cpp
    tests/schwab_trading_venue_test.cpp
    tests/kraken_trading_venue_test.cpp
    tests/binanceus_api_test.cpp
    tests/binanceus_trading_venue_test.cpp
    tests/risk_gate_test.cpp
    tests/run_report_test.cpp
    tests/session_gated_venue_test.cpp
    tests/runner_test.cpp
    tests/run_recorder_test.cpp
    tests/backtest_test.cpp
    tests/backtest_db_test.cpp
    tests/backtest_summary_test.cpp
    tests/random_entries_test.cpp
    tests/sweep_test.cpp
    tests/ma_crossover_test.cpp
    tests/mean_reversion_test.cpp
    tests/squeeze_breakout_test.cpp
    tests/noise_breakout_test.cpp
    tests/migrate_test.cpp
    tests/momentum_rotation_test.cpp
    tests/trend_ensemble_test.cpp
    tests/spot_book_test.cpp
    tests/position_sizing_test.cpp
    tests/single_order_position_test.cpp
    tests/trade_side_test.cpp
    tests/market_maker_test.cpp
    tests/config_test.cpp
    tests/guarded_callback_test.cpp
    tests/order_recovery_test.cpp
    tests/logging_setup.cpp
  )
  target_link_libraries(kestrel_tests PRIVATE kestrel::kestrel GTest::gtest_main)
  target_compile_options(kestrel_tests PRIVATE ${KESTREL_WARNINGS})
  # src for the library's internal headers (db/migrations.hpp).
  target_include_directories(kestrel_tests PRIVATE tests src)
  target_compile_definitions(kestrel_tests PRIVATE
    KESTREL_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  if(TARGET kestrel_app)
    add_dependencies(kestrel_tests kestrel_app)
    set_source_files_properties(tests/backtest_test.cpp PROPERTIES
      COMPILE_DEFINITIONS KESTREL_TEST_APP_BIN="$<TARGET_FILE:kestrel_app>")
  endif()
  include(GoogleTest)
  string(CONCAT _kestrel_db_test_filter "MigrateTest.*:"
    "AccountFillStoreTest.*:BacktestDbTest.*:BarStoreTest.*:CompressedQuoteStoreTest.*:DatabentoDbTest.*:FixtureDataTest.*:MarketTradeStoreTest.*:QuoteStoreTest.*:ScreenStoreTest.*:PaperAccountStoreTest.*:StrategyStateStoreTest.*:TradeStoreTest.*")
  string(APPEND _kestrel_db_test_filter ":RunReportDbTest.*")
  gtest_discover_tests(kestrel_tests
    DISCOVERY_MODE PRE_TEST
    TEST_FILTER "-${_kestrel_db_test_filter}"
    TEST_LIST kestrel_unit_TESTS)
  # Database suites carry RUN_SERIAL so TimescaleDB chunk compression/
  # decompression and DDL never race under `ctest -j`, while non-DB unit and
  # CLI tests run in parallel.
  gtest_discover_tests(kestrel_tests
    DISCOVERY_MODE PRE_TEST
    TEST_FILTER "${_kestrel_db_test_filter}"
    TEST_LIST kestrel_db_TESTS
    PROPERTIES RUN_SERIAL TRUE)
  file(WRITE "${CMAKE_BINARY_DIR}/CTestCustom.cmake"
    "if(\"\$ENV{KESTREL_TEST_DBNAME}\" STREQUAL \"\")\n"
    "  message(WARNING \"KESTREL_TEST_DBNAME is not set: PostgreSQL / \"\n"
    "    \"TimescaleDB integration tests will be SKIPPED (see docs/testing.md).\")\n"
    "endif()\n")
endif()
