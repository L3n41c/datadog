# src/core/CMakeLists.txt

# libdatadog_core.so: shared core library linked by datadogd, datadogctl and every plugin (doc 08).
# Public symbols are exported with DATADOG_API; everything else is hidden.

add_library(datadog_core SHARED core.cpp config.cpp config_grammar.cpp plugin_api.cpp)
add_library(Datadog::core ALIAS datadog_core)

target_compile_definitions(datadog_core PRIVATE DATADOG_CORE_BUILD)

# PUBLIC: the public headers (config.hpp, plugin_api.hpp) expose Boost.JSON / Boost.URL types.
target_link_libraries(datadog_core PUBLIC Boost::headers Boost::json Boost::url)

# GCC (15/16) with ASan at -O1 emits a -Wstringop-overflow false positive from the system header
# boost/json/storage_ptr.hpp when boost::json::value objects are built in config.cpp (the atomic
# refcount access is guarded by is_shared() inside that Boost header). The rule is objectively
# inapplicable there, so the diagnostic is disabled for this one source file only (AGENTS.md).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set_source_files_properties(config.cpp PROPERTIES COMPILE_OPTIONS -Wno-stringop-overflow)
endif()

target_include_directories(datadog_core PUBLIC "${CMAKE_SOURCE_DIR}/include"
                                               "${CMAKE_BINARY_DIR}/include")

set_target_properties(
    datadog_core
    PROPERTIES PREFIX "lib"
               CXX_VISIBILITY_PRESET hidden
               VISIBILITY_INLINES_HIDDEN ON)

install(TARGETS datadog_core LIBRARY DESTINATION lib)

# --- Unit tests ---
if(BUILD_TESTING AND DATADOG_BUILD_GTESTS)
    add_executable(test_datadog_core test_datadog_core.cpp)
    target_link_libraries(test_datadog_core PRIVATE GTest::gtest_main Datadog::core)
    gtest_discover_tests(test_datadog_core DISCOVERY_MODE PRE_TEST)
endif()
