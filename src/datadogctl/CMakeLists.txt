# src/datadogctl/CMakeLists.txt

# GCC (15/16) with ASan at -O1 emits a -Wstringop-overflow false positive from the system header
# boost/json/storage_ptr.hpp when boost::json::value objects are built in cli.cpp (the atomic
# refcount access is guarded by is_shared() inside that Boost header). Same category as the src/core
# suppression — see src/core/CMakeLists.txt: system-header false positive under a sanitizer,
# disabled for this one source file only (AGENTS.md).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(DATADOG_ASAN_STRINGOP_FP_SOURCES cli.cpp test_datadogctl.cpp)
    set_source_files_properties(${DATADOG_ASAN_STRINGOP_FP_SOURCES}
                                PROPERTIES COMPILE_OPTIONS -Wno-stringop-overflow)
endif()

add_executable(datadogctl main.cpp cli.cpp)

target_link_libraries(datadogctl PRIVATE Datadog::core Boost::program_options)

target_include_directories(datadogctl PRIVATE "${CMAKE_SOURCE_DIR}/include"
                                              "${CMAKE_BINARY_DIR}/include")

# --- Unit tests ---
if(BUILD_TESTING AND DATADOG_BUILD_GTESTS)
    add_executable(test_datadogctl test_datadogctl.cpp cli.cpp)
    target_link_libraries(test_datadogctl PRIVATE GTest::gtest_main Datadog::core
                                                  Boost::program_options)
    target_include_directories(
        test_datadogctl PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/include"
                                "${CMAKE_BINARY_DIR}/include")
    gtest_discover_tests(test_datadogctl DISCOVERY_MODE PRE_TEST)
endif()
