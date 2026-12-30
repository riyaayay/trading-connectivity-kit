cmake_minimum_required(VERSION 3.16)
project(trading_connectivity_kit LANGUAGES CXX)

option(KIT_SANITIZE "Enable AddressSanitizer and UndefinedBehaviorSanitizer on C++17 targets" OFF)
option(KIT_FUZZ "Build only libFuzzer targets (requires clang++)" OFF)

if(KIT_FUZZ)
    add_library(fix_codec_fuzz STATIC gateway/fix_codec.cpp)
    target_include_directories(fix_codec_fuzz PUBLIC "${CMAKE_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/gateway")
    set_target_properties(fix_codec_fuzz PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    target_compile_options(fix_codec_fuzz PRIVATE -Wall -Wextra -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)

    if(EXISTS "${CMAKE_SOURCE_DIR}/tests/fuzz/fuzz_fix.cpp")
        add_executable(fuzz_fix tests/fuzz/fuzz_fix.cpp)
        set_target_properties(fuzz_fix PROPERTIES
            CXX_STANDARD 17
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
        )
        target_link_libraries(fuzz_fix PRIVATE fix_codec_fuzz)
        target_compile_options(fuzz_fix PRIVATE -Wall -Wextra -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
        target_link_options(fuzz_fix PRIVATE -fsanitize=fuzzer,address,undefined)
    endif()

    add_library(kit_feed_fuzz STATIC feed/mold.cpp feed/itch.cpp feed/book.cpp feed/recovery.cpp)
    target_include_directories(kit_feed_fuzz PUBLIC "${CMAKE_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/feed")
    set_target_properties(kit_feed_fuzz PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    target_compile_options(kit_feed_fuzz PRIVATE -Wall -Wextra -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)

    if(EXISTS "${CMAKE_SOURCE_DIR}/tests/fuzz/fuzz_mold.cpp")
        add_executable(fuzz_mold tests/fuzz/fuzz_mold.cpp)
        set_target_properties(fuzz_mold PROPERTIES
            CXX_STANDARD 17
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
        )
        target_link_libraries(fuzz_mold PRIVATE kit_feed_fuzz)
        target_compile_options(fuzz_mold PRIVATE -Wall -Wextra -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
        target_link_options(fuzz_mold PRIVATE -fsanitize=fuzzer,address,undefined)
    endif()
    return()
endif()

enable_testing()

find_package(Threads REQUIRED)
find_library(QUICKFIX_LIBRARY quickfix REQUIRED)

add_executable(sim_exchange sim/sim_exchange.cpp)
set_target_properties(sim_exchange PROPERTIES
    CXX_STANDARD 14
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_link_libraries(sim_exchange PRIVATE "${QUICKFIX_LIBRARY}" Threads::Threads)

function(kit_configure_cxx17 target)
    set_target_properties(${target} PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    target_compile_options(${target} PRIVATE -Wall -Wextra)
    if(KIT_SANITIZE)
        target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    endif()
endfunction()

add_library(fix_codec STATIC gateway/fix_codec.cpp)
target_include_directories(fix_codec PUBLIC "${CMAKE_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/gateway")
kit_configure_cxx17(fix_codec)

add_library(session STATIC gateway/session.cpp)
target_link_libraries(session PUBLIC fix_codec)
kit_configure_cxx17(session)

add_library(journal STATIC gateway/journal.cpp)
target_include_directories(journal PUBLIC "${CMAKE_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/gateway")
kit_configure_cxx17(journal)

add_library(orders STATIC gateway/orders.cpp)
target_include_directories(orders PUBLIC "${CMAKE_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/gateway")
kit_configure_cxx17(orders)

add_library(resend STATIC gateway/resend.cpp)
target_link_libraries(resend PUBLIC orders)
kit_configure_cxx17(resend)

add_executable(gateway gateway/main.cpp)
target_link_libraries(gateway PRIVATE session resend orders journal fix_codec Threads::Threads)
kit_configure_cxx17(gateway)

add_library(kit_feed STATIC feed/mold.cpp feed/itch.cpp feed/book.cpp feed/recovery.cpp)
target_include_directories(kit_feed PUBLIC "${CMAKE_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/feed")
kit_configure_cxx17(kit_feed)

add_executable(adaptor feed/main.cpp)
target_link_libraries(adaptor PRIVATE kit_feed Threads::Threads)
kit_configure_cxx17(adaptor)

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/unit/test_codec.cpp")
    find_package(GTest REQUIRED)
    add_executable(unit_codec tests/unit/test_codec.cpp)
    target_link_libraries(unit_codec PRIVATE fix_codec GTest::gtest_main Threads::Threads)
    kit_configure_cxx17(unit_codec)
    add_test(NAME unit_codec COMMAND unit_codec)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/unit/test_session.cpp")
    find_package(GTest REQUIRED)
    add_executable(unit_session tests/unit/test_session.cpp)
    target_link_libraries(unit_session PRIVATE session fix_codec GTest::gtest_main Threads::Threads)
    kit_configure_cxx17(unit_session)
    add_test(NAME unit_session COMMAND unit_session)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/unit/test_session_gap.cpp")
    find_package(GTest REQUIRED)
    add_executable(unit_session_gap tests/unit/test_session_gap.cpp)
    target_link_libraries(unit_session_gap PRIVATE session fix_codec GTest::gtest_main Threads::Threads)
    kit_configure_cxx17(unit_session_gap)
    add_test(NAME unit_session_gap COMMAND unit_session_gap)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/unit/test_journal.cpp")
    find_package(GTest REQUIRED)
    add_executable(unit_journal tests/unit/test_journal.cpp)
    target_link_libraries(unit_journal PRIVATE journal GTest::gtest_main Threads::Threads)
    kit_configure_cxx17(unit_journal)
    add_test(NAME unit_journal COMMAND unit_journal)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/unit/test_orders.cpp")
    find_package(GTest REQUIRED)
    add_executable(unit_orders tests/unit/test_orders.cpp)
    target_link_libraries(unit_orders PRIVATE orders GTest::gtest_main Threads::Threads)
    kit_configure_cxx17(unit_orders)
    add_test(NAME unit_orders COMMAND unit_orders)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/unit/test_resend_plan.cpp")
    find_package(GTest REQUIRED)
    add_executable(unit_resend_plan tests/unit/test_resend_plan.cpp)
    target_link_libraries(unit_resend_plan PRIVATE resend orders GTest::gtest_main Threads::Threads)
    kit_configure_cxx17(unit_resend_plan)
    add_test(NAME unit_resend_plan COMMAND unit_resend_plan)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/unit/test_itch.cpp")
    find_package(GTest REQUIRED)
    add_executable(unit_itch tests/unit/test_itch.cpp)
    target_link_libraries(unit_itch PRIVATE kit_feed GTest::gtest_main Threads::Threads)
    kit_configure_cxx17(unit_itch)
    add_test(NAME unit_itch COMMAND unit_itch)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/unit/test_book.cpp")
    find_package(GTest REQUIRED)
    add_executable(unit_book tests/unit/test_book.cpp)
    target_link_libraries(unit_book PRIVATE kit_feed GTest::gtest_main Threads::Threads)
    kit_configure_cxx17(unit_book)
    add_test(NAME unit_book COMMAND unit_book)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/unit/test_recovery.cpp")
    find_package(GTest REQUIRED)
    add_executable(unit_recovery tests/unit/test_recovery.cpp)
    target_link_libraries(unit_recovery PRIVATE kit_feed GTest::gtest_main Threads::Threads)
    kit_configure_cxx17(unit_recovery)
    add_test(NAME unit_recovery COMMAND unit_recovery)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/unit/test_recovery_property.cpp")
    find_package(GTest REQUIRED)
    add_executable(unit_recovery_property tests/unit/test_recovery_property.cpp)
    target_link_libraries(unit_recovery_property PRIVATE kit_feed GTest::gtest_main Threads::Threads)
    kit_configure_cxx17(unit_recovery_property)
    add_test(NAME unit_recovery_property COMMAND unit_recovery_property)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/bench/bench_fix.cpp")
    add_executable(bench_fix bench/bench_fix.cpp)
    target_link_libraries(bench_fix PRIVATE fix_codec)
    kit_configure_cxx17(bench_fix)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/bench/bench_feed.cpp")
    add_executable(bench_feed bench/bench_feed.cpp)
    target_link_libraries(bench_feed PRIVATE kit_feed)
    kit_configure_cxx17(bench_feed)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/probes/probe_quickfix.py")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(
        NAME probe_quickfix
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/probes/probe_quickfix.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
endif()
