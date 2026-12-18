cmake_minimum_required(VERSION 3.20)
project(binance_equity_microstructure VERSION 0.6.0 LANGUAGES CXX)

option(BEM_BUILD_TESTS "Build deterministic core tests" ON)
option(BEM_BUILD_LIVE_CAPTURE "Build the read-only Binance capture program" ON)

find_package(Threads REQUIRED)

function(bem_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /EHsc)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

add_library(bem_core
    src/decimal.cpp
    src/rules.cpp
    src/json.cpp
    src/book.cpp
    src/features.cpp
    src/record.cpp
    src/async_recorder.cpp
    src/clock.cpp
    src/engine.cpp
    src/paper.cpp
    src/strategy.cpp
    src/player.cpp
    src/replay.cpp
    src/market_hours.cpp
    src/live_risk.cpp
    src/live_ledger.cpp
    src/binance_state.cpp
    src/backtest.cpp
    src/capture_session.cpp)
target_include_directories(bem_core PUBLIC include)
target_compile_features(bem_core PUBLIC cxx_std_20)
target_link_libraries(bem_core PUBLIC Threads::Threads)
bem_warnings(bem_core)

add_executable(bem_replay apps/replay.cpp)
target_link_libraries(bem_replay PRIVATE bem_core)
bem_warnings(bem_replay)

add_executable(bem_paper apps/paper.cpp)
target_link_libraries(bem_paper PRIVATE bem_core)
bem_warnings(bem_paper)

add_executable(bem_backtest apps/backtest.cpp)
target_link_libraries(bem_backtest PRIVATE bem_core)
bem_warnings(bem_backtest)

if(BEM_BUILD_LIVE_CAPTURE)
    add_library(bem_net src/net.cpp src/binance_rest.cpp src/live_trader.cpp src/pending_reconcile.cpp)
    target_link_libraries(bem_net PUBLIC bem_core)
    bem_warnings(bem_net)
    if(WIN32)
        target_link_libraries(bem_net PRIVATE winhttp bcrypt)
    else()
        find_package(OpenSSL REQUIRED)
        find_package(CURL REQUIRED)
        target_link_libraries(bem_net PRIVATE OpenSSL::SSL OpenSSL::Crypto CURL::libcurl)
    endif()
    add_executable(bem_capture apps/capture.cpp)
    target_link_libraries(bem_capture PRIVATE bem_core bem_net)
    target_compile_definitions(bem_capture PRIVATE BEM_VERSION="${PROJECT_VERSION}")
    bem_warnings(bem_capture)
    add_executable(bem_private_monitor apps/private_monitor.cpp)
    target_link_libraries(bem_private_monitor PRIVATE bem_net)
    bem_warnings(bem_private_monitor)
    add_executable(bem_live apps/live.cpp)
    target_link_libraries(bem_live PRIVATE bem_net)
    bem_warnings(bem_live)
    add_executable(bem_emergency_close apps/emergency_close.cpp)
    target_link_libraries(bem_emergency_close PRIVATE bem_net)
    bem_warnings(bem_emergency_close)
    add_executable(bem_reconcile_pending apps/reconcile_pending.cpp)
    target_link_libraries(bem_reconcile_pending PRIVATE bem_net)
    bem_warnings(bem_reconcile_pending)
endif()

if(BEM_BUILD_TESTS)
    enable_testing()
    add_executable(bem_tests tests/test_core.cpp)
    target_link_libraries(bem_tests PRIVATE bem_core)
    bem_warnings(bem_tests)
    add_test(NAME bem_core_tests COMMAND bem_tests)
    add_executable(bem_live_ledger_tests tests/test_live_ledger.cpp)
    target_link_libraries(bem_live_ledger_tests PRIVATE bem_core)
    if(MSVC)
        target_compile_options(bem_live_ledger_tests PRIVATE /UNDEBUG)
    else()
        target_compile_options(bem_live_ledger_tests PRIVATE -UNDEBUG)
    endif()
    bem_warnings(bem_live_ledger_tests)
    add_test(NAME bem_live_ledger_tests COMMAND bem_live_ledger_tests)
    add_executable(bem_binance_state_tests tests/test_binance_state.cpp)
    target_link_libraries(bem_binance_state_tests PRIVATE bem_core)
    if(MSVC)
        target_compile_options(bem_binance_state_tests PRIVATE /UNDEBUG)
    else()
        target_compile_options(bem_binance_state_tests PRIVATE -UNDEBUG)
    endif()
    bem_warnings(bem_binance_state_tests)
    add_test(NAME bem_binance_state_tests COMMAND bem_binance_state_tests)
    # Capture session against scripted feeds: disconnects, gaps, REST failures, disk.
    add_executable(bem_capture_tests tests/test_capture.cpp)
    target_link_libraries(bem_capture_tests PRIVATE bem_core)
    bem_warnings(bem_capture_tests)
    add_test(NAME bem_capture_tests COMMAND bem_capture_tests)
    # Top of book, event time, fill models, the touch quoter, the player and the backtest.
    add_executable(bem_strategy_tests tests/test_strategy.cpp)
    target_link_libraries(bem_strategy_tests PRIVATE bem_core)
    bem_warnings(bem_strategy_tests)
    add_test(NAME bem_strategy_tests COMMAND bem_strategy_tests)
    if(BEM_BUILD_LIVE_CAPTURE)
        add_executable(bem_binance_rest_tests tests/test_binance_rest.cpp)
        target_link_libraries(bem_binance_rest_tests PRIVATE bem_net)
        if(MSVC)
            target_compile_options(bem_binance_rest_tests PRIVATE /UNDEBUG)
        else()
            target_compile_options(bem_binance_rest_tests PRIVATE -UNDEBUG)
        endif()
        bem_warnings(bem_binance_rest_tests)
        add_test(NAME bem_binance_rest_tests COMMAND bem_binance_rest_tests)
        add_executable(bem_live_trader_tests tests/test_live_trader.cpp)
        target_link_libraries(bem_live_trader_tests PRIVATE bem_net)
        if(MSVC)
            target_compile_options(bem_live_trader_tests PRIVATE /UNDEBUG)
        else()
            target_compile_options(bem_live_trader_tests PRIVATE -UNDEBUG)
        endif()
        bem_warnings(bem_live_trader_tests)
        add_test(NAME bem_live_trader_tests COMMAND bem_live_trader_tests)
    endif()
endif()
