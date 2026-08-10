cmake_minimum_required(VERSION 3.16)

project(xui_traffic_reporter
    VERSION 0.1.0
    DESCRIPTION "Daily 3X-UI traffic reporter"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Core dependencies (Debian: libcurl4-openssl-dev libsqlite3-dev
# nlohmann-json3-dev). SQLite is linked by a later task but is found here so
# the full project configures in one pass.
find_package(nlohmann_json REQUIRED)
find_package(CURL REQUIRED)
find_package(SQLite3 REQUIRED)

# SQLite3::SQLite3 is the modern imported target (CMake >= 3.19). Older CMake
# (3.14..3.18, e.g. the Debian 11 toolchain this project targets) only
# provides the older SQLite::SQLite3 target, whose modern CMake marks as
# DEPRECATED. Pick whichever target exists so both the current toolchain and
# an older Debian CMake configure cleanly without the deprecation warning.
if(TARGET SQLite3::SQLite3)
    set(XUI_SQLITE3_TARGET SQLite3::SQLite3)
else()
    set(XUI_SQLITE3_TARGET SQLite::SQLite3)
endif()

add_library(xui_reporter STATIC
    src/config.cpp
    src/logger.cpp
    src/http_client.cpp
    src/three_xui_parser.cpp
    src/three_xui_client.cpp
    src/delta_calculator.cpp
    src/database.cpp
    src/report_formatter.cpp
    src/telegram_client.cpp
    src/cli.cpp
    src/time_utils.cpp
    src/orchestrator.cpp
)
target_include_directories(xui_reporter PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(xui_reporter PUBLIC nlohmann_json::nlohmann_json
                                          PRIVATE CURL::libcurl ${XUI_SQLITE3_TARGET})
target_compile_definitions(xui_reporter PRIVATE "XUI_VERSION=\"${PROJECT_VERSION}\"")

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(xui_reporter PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(xui_traffic_reporter src/main.cpp)
target_link_libraries(xui_traffic_reporter PRIVATE xui_reporter)

enable_testing()
add_subdirectory(tests)
