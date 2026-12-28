cmake_minimum_required(VERSION 3.20)
project(ao_gateway LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

find_package(Threads REQUIRED)

# 找到 SQLite3（Ubuntu: sudo apt install libsqlite3-dev）
find_path(SQLITE3_INCLUDE_DIR sqlite3.h)
find_library(SQLITE3_LIBRARY sqlite3)
if(NOT SQLITE3_INCLUDE_DIR OR NOT SQLITE3_LIBRARY)
    message(FATAL_ERROR "libsqlite3-dev not found: sudo apt install libsqlite3-dev")
endif()

set(AO_SOURCES
    ao_protocol.cpp
    epoll_server.cpp
    worker_pool.cpp
    db_writer.cpp
    http_api.cpp
)

add_executable(ao-gateway main.cpp ${AO_SOURCES})
target_include_directories(ao-gateway PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SQLITE3_INCLUDE_DIR})
target_link_libraries(ao-gateway PRIVATE Threads::Threads ${SQLITE3_LIBRARY})
target_compile_options(ao-gateway PRIVATE -Wall -Wextra -O2)

# 单元测试 / 集成测试（自带环回 TCP client + HTTP client）
enable_testing()
add_executable(ao-gateway-tests tests/test_gateway.cpp ${AO_SOURCES})
target_include_directories(ao-gateway-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SQLITE3_INCLUDE_DIR})
target_link_libraries(ao-gateway-tests PRIVATE Threads::Threads ${SQLITE3_LIBRARY})
target_compile_options(ao-gateway-tests PRIVATE -Wall -Wextra)
add_test(NAME ao_gateway_tests COMMAND ao-gateway-tests)

# 多设备长连接压测器
add_executable(ao-stress tools/stress.cpp ao_protocol.cpp)
target_include_directories(ao-stress PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(ao-stress PRIVATE Threads::Threads)
target_compile_options(ao-stress PRIVATE -Wall -Wextra -O2)
