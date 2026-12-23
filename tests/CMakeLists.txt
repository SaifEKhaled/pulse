include(FetchContent)
FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

add_executable(storage_tests
    test_encoding.cpp
    test_files.cpp
    test_engine.cpp
)
target_link_libraries(storage_tests PRIVATE storage GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(storage_tests)
