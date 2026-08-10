# Task 1 test targets. Later tasks add test_config equivalents for
# parser/delta/database/report/split modules.

add_executable(test_config test_config.cpp)
target_link_libraries(test_config PRIVATE xui_reporter)
add_test(NAME config COMMAND test_config)

add_executable(test_logger test_logger.cpp)
target_link_libraries(test_logger PRIVATE xui_reporter)
add_test(NAME logger COMMAND test_logger)

add_executable(test_redact test_redact.cpp)
target_link_libraries(test_redact PRIVATE xui_reporter)
add_test(NAME redact COMMAND test_redact)

add_executable(test_parser test_parser.cpp)
target_link_libraries(test_parser PRIVATE xui_reporter)
target_compile_definitions(test_parser PRIVATE
    "XUI_FIXTURES_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/fixtures\"")
add_test(NAME parser COMMAND test_parser)

add_executable(test_http_three_xui test_http_three_xui.cpp)
target_link_libraries(test_http_three_xui PRIVATE xui_reporter)
add_test(NAME http_three_xui COMMAND test_http_three_xui)

add_executable(test_delta test_delta.cpp)
target_link_libraries(test_delta PRIVATE xui_reporter)
add_test(NAME delta COMMAND test_delta)

add_executable(test_database test_database.cpp)
target_link_libraries(test_database PRIVATE xui_reporter ${XUI_SQLITE3_TARGET})
add_test(NAME database COMMAND test_database)

add_executable(test_formatter test_formatter.cpp)
target_link_libraries(test_formatter PRIVATE xui_reporter)
add_test(NAME formatter COMMAND test_formatter)

add_executable(test_message_split test_message_split.cpp)
target_link_libraries(test_message_split PRIVATE xui_reporter)
add_test(NAME message_split COMMAND test_message_split)

add_executable(test_telegram test_telegram.cpp)
target_link_libraries(test_telegram PRIVATE xui_reporter)
add_test(NAME telegram COMMAND test_telegram)

add_executable(test_cli test_cli.cpp)
target_link_libraries(test_cli PRIVATE xui_reporter)
add_test(NAME cli COMMAND test_cli)

add_executable(test_time_utils test_time_utils.cpp)
target_link_libraries(test_time_utils PRIVATE xui_reporter)
add_test(NAME time_utils COMMAND test_time_utils)

add_executable(test_orchestrator test_orchestrator.cpp)
target_link_libraries(test_orchestrator PRIVATE xui_reporter ${XUI_SQLITE3_TARGET})
add_test(NAME orchestrator COMMAND test_orchestrator)

set_tests_properties(config logger redact parser http_three_xui delta database
                     formatter message_split telegram cli time_utils orchestrator
                     PROPERTIES TIMEOUT 90)
