# src/datadogd/CMakeLists.txt

# GCC (15/16) with ASan at -O1 emits a -Wstringop-overflow false positive from the system header
# boost/json/storage_ptr.hpp when boost::json::value objects are built in the test file (the atomic
# refcount access is guarded by is_shared() inside that Boost header). Same category as the src/core
# suppression — see src/core/CMakeLists.txt: system-header false positive under a sanitizer,
# disabled for this one source file only (AGENTS.md).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set_source_files_properties(test_datadogd.cpp PROPERTIES COMPILE_OPTIONS -Wno-stringop-overflow)
endif()

add_executable(datadogd main.cpp cli.cpp daemon.cpp)

target_link_libraries(datadogd PRIVATE Datadog::core Boost::program_options)

target_include_directories(
    datadogd PRIVATE "${CMAKE_SOURCE_DIR}/include" "${CMAKE_BINARY_DIR}/include"
                     "${CMAKE_SOURCE_DIR}/src/core")

# --- Unit tests ---
if(BUILD_TESTING AND DATADOG_BUILD_GTESTS)
    add_executable(test_datadogd test_datadogd.cpp cli.cpp daemon.cpp)
    target_link_libraries(test_datadogd PRIVATE GTest::gtest_main Datadog::core
                                                Boost::program_options)
    target_include_directories(
        test_datadogd PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/include"
                              "${CMAKE_BINARY_DIR}/include" "${CMAKE_SOURCE_DIR}/src/core")
    # Directory of the test plugin .so files (built in src/core, next to test_datadog_core), used by
    # the end-to-end daemon test as its [core] plugin_path.
    target_compile_definitions(
        test_datadogd PRIVATE DATADOG_TEST_PLUGIN_DIR="$<TARGET_FILE_DIR:test_plugin_stay>")
    add_dependencies(test_datadogd test_plugin_stay)
    gtest_discover_tests(test_datadogd DISCOVERY_MODE PRE_TEST)
endif()
