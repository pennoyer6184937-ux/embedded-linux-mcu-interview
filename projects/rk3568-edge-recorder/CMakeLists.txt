cmake_minimum_required(VERSION 3.16)
project(rk3568_edge_recorder VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(ENABLE_ASAN "Enable AddressSanitizer and UBSan for debug testing" OFF)
option(ENABLE_JPEG "Link libjpeg-turbo if installed on target" OFF)

find_package(Threads REQUIRED)

# 核心头文件与源码
add_executable(edge_recorder
    src/main.cpp
    src/protocol.cpp
    src/db_writer.cpp
    src/s05_verify.cpp
    src/s06_verify.cpp
    src/serial_ingest.cpp
    src/storage_sqlite.cpp
    src/v4l2_camera.cpp
    src/v4l2_ring_buffer.cpp
    src/camera_service.cpp
    src/event_exporter.cpp
    src/epoll_reactor.cpp
)

target_include_directories(edge_recorder PRIVATE include)

target_compile_options(edge_recorder PRIVATE
    -Wall -Wextra -Wpedantic
    $<$<CONFIG:Debug>:-g -O0>
    $<$<CONFIG:Release>:-O2>
)

if(ENABLE_ASAN)
    target_compile_options(edge_recorder PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(edge_recorder PRIVATE -fsanitize=address,undefined)
endif()

find_package(OpenSSL QUIET)

# 依赖库：sqlite3、pthread（若系统已装 OpenSSL 则一并链接 libcrypto 用于 SHA-256）
target_link_libraries(edge_recorder PRIVATE
    Threads::Threads
    sqlite3
)

if(OpenSSL_FOUND)
    target_compile_definitions(edge_recorder PRIVATE HAVE_OPENSSL=1)
    target_link_libraries(edge_recorder PRIVATE OpenSSL::Crypto)
endif()

if(ENABLE_JPEG)
    target_compile_definitions(edge_recorder PRIVATE HAVE_LIBJPEG=1)
    target_link_libraries(edge_recorder PRIVATE jpeg)
endif()
