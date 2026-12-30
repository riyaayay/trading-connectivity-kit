cmake_minimum_required(VERSION 3.16)
project(trading_connectivity_kit LANGUAGES CXX)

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

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/probes/probe_quickfix.py")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(
        NAME probe_quickfix
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/probes/probe_quickfix.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
endif()
