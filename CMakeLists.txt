cmake_minimum_required(VERSION 4.0)

# Derive version from git before project() so it is available everywhere.
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(Version)

project(
    datadog
    VERSION ${DATADOG_VERSION_MAJOR}.${DATADOG_VERSION_MINOR}.${DATADOG_VERSION_PATCH}
    DESCRIPTION "Datadog agent with dynamic plugin architecture"
    LANGUAGES CXX)

# --- C++ standard ---
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wsign-conversion
        -Wshadow
        -Wold-style-cast
        -Wzero-as-null-pointer-constant
        -Werror
        -fstack-protector-strong)
    add_compile_options($<$<CONFIG:Release>:-D_FORTIFY_SOURCE=3>)
endif()

# --- Export compile commands for clangd / clang-tidy ---
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# --- Position Independent Code (required for shared libraries / plugins) ---
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# --- Generate version header ---
# configure_file() at configure time creates the initial version.h (also needed for IDE
# integration).  The version_header custom target below re-checks the git state on every build and
# regenerates version.h if the version has changed (commit, checkout, tag, or dirty state).
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/include/datadog/version.h.in"
               "${CMAKE_CURRENT_BINARY_DIR}/include/datadog/version.h" @ONLY)

# Compiled-in default plugin directory (doc 02): <install-prefix>/lib/datadog/plugins.
set(DATADOG_DEFAULT_PLUGIN_DIR "${CMAKE_INSTALL_PREFIX}/lib/datadog/plugins")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/include/datadog/paths.h.in"
               "${CMAKE_CURRENT_BINARY_DIR}/include/datadog/paths.h" @ONLY)

# Build-time version header check: runs Version.cmake in script mode on every build.
# configure_file() inside the script only updates the timestamp when content changes, so dependent
# files are recompiled only when the version actually differs.
add_custom_target(
    version_header
    COMMAND
        ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
        -DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/Version.cmake
    COMMENT "Checking version header"
    VERBATIM)

# --- Global include directories ---
include_directories("${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_BINARY_DIR}/include")

# --- Options ---
option(BUILD_TESTING "Build unit tests" ON)
option(DATADOG_BUILD_GTESTS "Build GoogleTest unit tests" ON)
option(ENABLE_COVERAGE "Enable code coverage instrumentation" OFF)
option(ENABLE_FUZZER "Enable libFuzzer targets" OFF)
option(DATADOG_BUILD_DOCS "Build Doxygen documentation" OFF)

# --- Optional libsystemd for native journald logging (doc 04) ---
# libsystemd is a host OS library (the daemon talks to the host journald), so it comes from the
# system package libsystemd-dev — installed explicitly in the CI workflows — not from vcpkg (its
# libsystemd port fails to build on the CI runner images). Detected via pkg-config, then
# find_path/find_library; controlled by DATADOG_WITH_SYSTEMD.
option(DATADOG_WITH_SYSTEMD "Use libsystemd for native journald logging (Linux only)" ON)
if(DATADOG_WITH_SYSTEMD
   AND UNIX
   AND NOT APPLE)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LIBSYSTEMD QUIET IMPORTED_TARGET libsystemd)
    endif()
    if(LIBSYSTEMD_FOUND)
        add_library(Datadog::systemd ALIAS PkgConfig::LIBSYSTEMD)
    else()
        # Local build without vcpkg: system libsystemd.
        find_path(LIBSYSTEMD_INCLUDE_DIR systemd/sd-journal.h)
        find_library(LIBSYSTEMD_LIBRARY NAMES systemd)
        if(LIBSYSTEMD_INCLUDE_DIR AND LIBSYSTEMD_LIBRARY)
            add_library(Datadog::systemd INTERFACE IMPORTED)
            set_target_properties(
                Datadog::systemd
                PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${LIBSYSTEMD_INCLUDE_DIR}"
                           INTERFACE_LINK_LIBRARIES "${LIBSYSTEMD_LIBRARY}")
        endif()
    endif()
    if(NOT TARGET Datadog::systemd)
        message(WARNING "DATADOG_WITH_SYSTEMD is ON but libsystemd was not found; "
                        "native journald logging will be disabled")
    endif()
endif()

# --- Dependencies ---
# Compiled Boost components; header-only ones (dll, asio, spirit, describe) come with
# Boost::headers.
find_package(Boost REQUIRED COMPONENTS log program_options url json)
find_package(Threads REQUIRED)

# --- Testing ---
if(BUILD_TESTING)
    enable_testing()
endif()

if(BUILD_TESTING AND DATADOG_BUILD_GTESTS)
    find_package(GTest REQUIRED)
    include(GoogleTest)
endif()

# --- Coverage instrumentation ---
if(ENABLE_COVERAGE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options(-fprofile-instr-generate -fcoverage-mapping)
        add_link_options(-fprofile-instr-generate -fcoverage-mapping)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
        add_compile_options(--coverage -O0 -g)
        add_link_options(--coverage)
    endif()
endif()

# --- Fuzzer guard: -fsanitize=fuzzer-no-link is Clang-only ---
if(ENABLE_FUZZER AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(
        FATAL_ERROR
            "ENABLE_FUZZER requires Clang (uses -fsanitize=fuzzer-no-link, "
            "which GCC does not support). Use the 'fuzzer' CMake preset "
            "(which selects clang++) or configure with -DCMAKE_CXX_COMPILER=clang++.")
endif()

# --- Subdirectories ---
add_subdirectory(src)

if(BUILD_TESTING)
    # Smoke tests: the real daemon needs a config file and a socket, so the smoke tests only
    # exercise the command line (the end-to-end path is covered by test_datadogd/test_datadog_core).
    add_test(NAME datadogd-smoke COMMAND datadogd --version)
    add_test(NAME datadogctl-smoke COMMAND datadogctl --help)
endif()

# --- All runtime and test targets ---
# Used below for the version_header dependency and by the 'coverage' target (cmake/Coverage.cmake)
# as llvm-cov objects.
set(DATADOG_ALL_TARGETS
    datadog_core
    datadogd
    datadogctl
    host_forwarder
    host_linux
    log_forwarder
    log_receiver_journald
    log_receiver_syslog
    log_receiver_file)
if(BUILD_TESTING AND DATADOG_BUILD_GTESTS)
    list(
        APPEND
        DATADOG_ALL_TARGETS
        test_datadog_core
        test_datadogd
        test_datadogctl
        test_host_forwarder
        test_host_linux
        test_log_forwarder
        test_log_receiver_journald
        test_log_receiver_syslog
        test_log_receiver_file
        test_plugin
        test_plugin_bad_abi
        test_plugin_no_descriptor
        test_plugin_stay)
endif()

# --- Make all targets depend on version header regeneration ---
foreach(target IN LISTS DATADOG_ALL_TARGETS)
    add_dependencies(${target} version_header)
endforeach()

# --- Coverage report target ---
# Defines the 'coverage' custom target (gcovr for GCC, llvm-cov for Clang). Included after
# add_subdirectory(src) so all instrumented targets exist.
if(ENABLE_COVERAGE)
    include(Coverage)
endif()

# --- Doxygen documentation ---
# Uses doxygen_add_docs with DOXYGEN_* variables (CMake FindDoxygen module). doxygen_add_docs
# generates its own Doxyfile from these variables. Theme: doxygen-awesome-css, fetched via
# FetchContent at configure time.
if(DATADOG_BUILD_DOCS)
    find_package(Doxygen REQUIRED COMPONENTS dot)

    # Fetch doxygen-awesome-css theme assets at configure time.
    include(FetchContent)
    FetchContent_Declare(
        doxygen-awesome-css
        GIT_REPOSITORY https://github.com/jothepro/doxygen-awesome-css.git
        # Pinned to immutable commit SHA for tag v2.4.1 (tags can be force-moved).
        GIT_TAG 1f3620084ff75734ed192101acf40e9dff01d848
        SOURCE_DIR "${CMAKE_CURRENT_BINARY_DIR}/doxygen-awesome-css")
    FetchContent_MakeAvailable(doxygen-awesome-css)

    # DOXYGEN_* variables consumed by doxygen_add_docs to customize the generated Doxyfile.
    set(DOXYGEN_PROJECT_NAME "datadog")
    set(DOXYGEN_PROJECT_NUMBER "${DATADOG_VERSION}")
    set(DOXYGEN_PROJECT_BRIEF "Datadog agent with dynamic plugin architecture")
    set(DOXYGEN_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/docs/api")
    set(DOXYGEN_GENERATE_LATEX "NO")
    set(DOXYGEN_GENERATE_XML "NO")
    set(DOXYGEN_GENERATE_RTF "NO")
    set(DOXYGEN_GENERATE_MAN "NO")
    set(DOXYGEN_SOURCE_BROWSER "YES")
    set(DOXYGEN_INLINE_SOURCES "NO")
    set(DOXYGEN_STRIP_CODE_COMMENTS "YES")
    set(DOXYGEN_VERBATIM_HEADERS "YES")
    set(DOXYGEN_WARN_IF_UNDOCUMENTED "YES")
    set(DOXYGEN_WARN_IF_DOC_ERROR "YES")
    set(DOXYGEN_WARN_NO_MATCHED_DOC "YES")
    set(DOXYGEN_WARN_LOGFILE "${CMAKE_CURRENT_BINARY_DIR}/docs/doxygen-warnings.log")
    set(DOXYGEN_RECURSIVE "YES")
    set(DOXYGEN_FILE_PATTERNS "*.h;*.hpp;*.hxx;*.cpp;*.cxx")
    set(DOXYGEN_EXCLUDE_PATTERNS "*/build/*;*/.git/*")
    set(DOXYGEN_ENABLE_PREPROCESSING "YES")
    set(DOXYGEN_MACRO_EXPANSION "NO")
    set(DOXYGEN_SEARCH_INCLUDES "YES")
    set(DOXYGEN_INCLUDE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/include"
                             "${CMAKE_CURRENT_BINARY_DIR}/include")
    set(DOXYGEN_PREDEFINED "")
    set(DOXYGEN_EXPAND_AS_DEFINED "")
    set(DOXYGEN_SKIP_FUNCTION_MACROS "YES")
    set(DOXYGEN_HAVE_DOT "YES")
    set(DOXYGEN_CLASS_DIAGRAMS "YES")
    set(DOXYGEN_HTML_DYNAMIC_MENUS "YES")
    set(DOXYGEN_HTML_DYNAMIC_SECTIONS "YES")
    set(DOXYGEN_HTML_INDEX_NUM_ENTRIES 100)
    set(DOXYGEN_GENERATE_TREEVIEW "YES")
    set(DOXYGEN_DISABLE_INDEX "NO")
    set(DOXYGEN_FULL_SIDEBAR "YES")
    set(DOXYGEN_HTML_COLORSTYLE_HUE 220)
    set(DOXYGEN_HTML_COLORSTYLE_SAT 100)
    set(DOXYGEN_HTML_COLORSTYLE_GAMMA 80)
    set(DOXYGEN_HTML_COLORSTYLE "LIGHT")
    # doxygen-awesome-css theme integration
    set(DOXYGEN_HTML_EXTRA_STYLESHEET
        "${CMAKE_CURRENT_BINARY_DIR}/doxygen-awesome-css/doxygen-awesome.css")
    set(DOXYGEN_HTML_EXTRA_FILES
        "${CMAKE_CURRENT_BINARY_DIR}/doxygen-awesome-css/doxygen-awesome-darkmode-toggle.js")

    doxygen_add_docs(docs "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src"
                     COMMENT "Generating Doxygen documentation with doxygen-awesome-css theme")
endif()
