cmake_minimum_required(VERSION 3.10)

project(HTTPServer)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

include_directories(include)

add_executable(
    http_server
    src/main.cpp
    src/server.cpp
    src/http_request.cpp
    src/router.cpp
    src/file_handler.cpp
    src/logger.cpp
    src/thread_pool.cpp
    src/server_stats.cpp
    src/mime_types.cpp
    src/config.cpp
)

target_link_libraries(http_server PRIVATE Threads::Threads)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(http_server PRIVATE -Wall -Wextra)
endif()