cmake_minimum_required(VERSION 3.20)
project(binance_equity_microstructure VERSION 0.4.0 LANGUAGES CXX)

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
    src/engine.cpp
    src/paper.cpp)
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

if(BEM_BUILD_LIVE_CAPTURE)
    add_library(bem_net src/net.cpp)
    target_link_libraries(bem_net PUBLIC bem_core)
    bem_warnings(bem_net)
    if(WIN32)
        target_link_libraries(bem_net PRIVATE winhttp)
    else()
        find_package(OpenSSL REQUIRED)
        find_package(CURL REQUIRED)
        target_link_libraries(bem_net PRIVATE OpenSSL::SSL OpenSSL::Crypto CURL::libcurl)
    endif()
    add_executable(bem_capture apps/capture.cpp)
    target_link_libraries(bem_capture PRIVATE bem_core bem_net)
    target_compile_definitions(bem_capture PRIVATE BEM_VERSION="${PROJECT_VERSION}")
    bem_warnings(bem_capture)
endif()

if(BEM_BUILD_TESTS)
    enable_testing()
    add_executable(bem_tests tests/test_core.cpp)
    target_link_libraries(bem_tests PRIVATE bem_core)
    bem_warnings(bem_tests)
    add_test(NAME bem_core_tests COMMAND bem_tests)
endif()
