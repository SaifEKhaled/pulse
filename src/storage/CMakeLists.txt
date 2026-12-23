# PULSE — storage module build configuration

add_library(storage STATIC
    storage_engine_stub.cpp
    crc32.cpp
    encoding.cpp
    series_key.cpp
    file_util.cpp
    wal.cpp
    segment.cpp
    manifest.cpp
    disk_engine.cpp
)

target_include_directories(storage PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

find_package(Threads REQUIRED)
target_link_libraries(storage PUBLIC Threads::Threads)
