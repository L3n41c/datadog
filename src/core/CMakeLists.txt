# src/core/CMakeLists.txt

# libdatadog_core.so: shared core library linked by datadogd, datadogctl and every plugin (doc 08).
# Public symbols are exported with DATADOG_API; everything else is hidden.

add_library(
    datadog_core SHARED
    component_manager.cpp
    core.cpp
    config.cpp
    config_grammar.cpp
    executors.cpp
    ipc.cpp
    ipc_client.cpp
    ipc_commands.cpp
    ipc_server.cpp
    logging.cpp
    plugin_api.cpp
    plugin_registry.cpp)
add_library(Datadog::core ALIAS datadog_core)

target_compile_definitions(datadog_core PRIVATE DATADOG_CORE_BUILD)

# PUBLIC: the public headers (config.hpp, plugin_api.hpp, logging.hpp) expose Boost.JSON / Boost.URL
# / Boost.Log types, so consumers need those targets too.
target_link_libraries(datadog_core PUBLIC Boost::headers Boost::json Boost::url Boost::log
                                          Threads::Threads)

# Native journald backend (doc 04): libsystemd comes from the host OS package (detected in the root
# CMakeLists as Datadog::systemd), never from vcpkg — controlled by DATADOG_WITH_SYSTEMD.
if(TARGET Datadog::systemd)
    target_link_libraries(datadog_core PRIVATE Datadog::systemd)
    target_compile_definitions(datadog_core PRIVATE DATADOG_WITH_SYSTEMD)
endif()

# GCC (15/16) with ASan at -O1 emits a -Wstringop-overflow false positive from the system header
# boost/json/storage_ptr.hpp when boost::json::value objects are built in config.cpp (the atomic
# refcount access is guarded by is_shared() inside that Boost header). The rule is objectively
# inapplicable there, so the diagnostic is disabled for this one source file only (AGENTS.md).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(DATADOG_ASAN_STRINGOP_FP_SOURCES config.cpp component_manager.cpp ipc.cpp ipc_commands.cpp
                                         ipc_server.cpp test_datadog_core.cpp)
    set_source_files_properties(${DATADOG_ASAN_STRINGOP_FP_SOURCES}
                                PROPERTIES COMPILE_OPTIONS -Wno-stringop-overflow)
endif()

# GCC with -fsanitize=thread misanalyzes Boost.Asio's aligned allocation in the system header
# boost/asio/detail/memory.hpp (-Wmismatched-new-delete false positive, triggered where the test TU
# instantiates the co_spawn/awaitable machinery). Same category as above: system-header false
# positive under a sanitizer, disabled for this one source file only (AGENTS.md).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_FLAGS MATCHES "fsanitize=thread")
    set_source_files_properties(test_datadog_core.cpp component_manager.cpp ipc_server.cpp
                                PROPERTIES COMPILE_OPTIONS -Wno-mismatched-new-delete)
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
    # So the test can include the internal detail/ headers (e.g. detail/dev_log_backend.hpp).
    target_include_directories(test_datadog_core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

    # Test plugin shared libraries loaded by the plugin_registry and component_manager tests (docs
    # 02, 06). Built into this directory, next to test_datadog_core, which locates them via its own
    # executable path.
    set(DATADOG_TEST_PLUGINS test_plugin test_plugin_bad_abi test_plugin_no_descriptor
                             test_plugin_stay)
    foreach(plugin ${DATADOG_TEST_PLUGINS})
        if(${plugin} STREQUAL "test_plugin_no_descriptor")
            set(PLUGIN_SOURCE testing/test_plugin_no_descriptor.cpp)
        elseif(${plugin} STREQUAL "test_plugin_stay")
            set(PLUGIN_SOURCE testing/test_plugin_stay.cpp)
        else()
            set(PLUGIN_SOURCE testing/test_plugin.cpp)
        endif()
        add_library(${plugin} SHARED "${PLUGIN_SOURCE}")
        target_link_libraries(${plugin} PRIVATE Datadog::core)
        set_target_properties(
            ${plugin}
            PROPERTIES PREFIX "lib"
                       CXX_VISIBILITY_PRESET hidden
                       VISIBILITY_INLINES_HIDDEN ON)
    endforeach()
    target_compile_definitions(test_plugin_bad_abi PRIVATE TEST_PLUGIN_BAD_ABI)
    add_dependencies(test_datadog_core ${DATADOG_TEST_PLUGINS})

    gtest_discover_tests(test_datadog_core DISCOVERY_MODE PRE_TEST)
endif()
