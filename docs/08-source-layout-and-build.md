# 08 — Source layout and build

## Directory layout

```text
include/datadog/               public headers of the core library (Doxygen-documented)
  plugin_api.hpp               component, plugin_descriptor, create_params, kPluginAbiVersion
  config.hpp                   config_value, config_atomic, common_config, config_ref, schema helpers
  severity.hpp                 severity enum + name conversions (doc 04; included by config.hpp)
  config_grammar.hpp           Boost.Spirit X3 grammar for the config file and single values
  plugin_registry.hpp          Boost.Dll wrapper (load/release, refcounting)
  component_manager.hpp        doc 06
  logging.hpp                  log_target parsing, start/stop_logging sinks, make_component_logger (doc 04)
  ipc.hpp                      protocol types (request/response), command iface, server+client
  version.h.in                 (existing) generated version header
  paths.h.in                   generated install-paths header (default plugin dir, doc 02)
src/
  core/                        target datadog_core → libdatadog_core.so (shared by all)
    CMakeLists.txt
    config.cpp  plugin_api.cpp  config_grammar.cpp  plugin_registry.cpp
    executors.cpp  component_manager.cpp  logging.cpp  ipc.cpp  ipc_server.cpp
    ipc_commands.cpp  ipc_client.cpp
    executors.hpp              worker pool, control plane, component launch/stop (doc 05)
    detail/make_shared.hpp         boost::make_shared wrapper, isolated for misc-include-cleaner
    detail/log_formatters.hpp      lambda record formatters + attribute extraction helpers
    detail/wait_until.hpp          shared control-strand suspension helper (docs 05/06/07)
    testing/                       test plugin .so sources loaded by the plugin_registry,
                                   component_manager and IPC tests, plus ipc_test_client.hpp
  datadogd/                    daemon executable (main.cpp, cli.cpp, daemon.cpp — doc 05 sequences)
  datadogctl/                  CLI executable (main.cpp, cli.cpp — doc 07 client)
  plugins/
    CMakeLists.txt             datadog_plugin(name ...) helper function
    host_forwarder/            one directory per plugin → libhost_forwarder.so
    host_linux/
    log_forwarder/
    log_receiver_journald/
    log_receiver_syslog/
    log_receiver_file/
tests are colocated: src/<dir>/test_<target>.cpp (existing convention), discovered with
GTest's gtest_discover_tests.
docs/                          this design (linked from AGENTS.md)
specs/                         functional specs submodule (read-only reference)
```

## Build rules

- One shared library `libdatadog_core.so` (target `datadog_core`) holds everything plugins and
  both executables share: the plugin ABI types, config machinery, registry, manager, logging
  setup, IPC. Public symbols are exported with a `DATADOG_API` macro
  (`BOOST_SYMBOL_EXPORT` / `__attribute__((visibility("default")))`); everything else in the
  core lib is hidden.
- `datadogd`, `datadogctl`, and every plugin link `datadog_core`. Plugins are `SHARED`
  libraries named `lib<name>.so` with `CXX_VISIBILITY_PRESET hidden`; only
  `kDatadogPlugin` is exported (doc 02). They install to `<prefix>/lib/datadog/plugins`.
- The `datadog_plugin(name <sources...>)` CMake function encapsulates: shared lib, prefix
  `lib`, hidden visibility, link to `datadog_core` + Boost, install rule, and the colocated
  `test_<name>` executable when `BUILD_TESTING` is on. New plugins add one line in
  `src/plugins/CMakeLists.txt`.
- `DATADOG_ALL_TARGETS` in the root `CMakeLists.txt` is extended with `datadog_core` (and its
  test target) so the `version_header` dependency and coverage keep working.

## Dependencies (vcpkg.json)

Existing: `boost-dll`, `boost-asio`, `gtest`, `benchmark`. To be added for the core:

| Package | Used for |
|---|---|
| `boost-log` (+ `boost-thread`) | logging (doc 04) |
| `boost-program-options` | CLI parsing (doc 07) |
| `boost-url` | `boost::urls::url` config values (doc 03) |
| `boost-json` | IPC protocol (doc 07) |
| `boost-spirit` | config grammar (header-only, doc 03) |
| `boost-describe` | config reflection (header-only, doc 03) |
| system `libsystemd-dev` (OS package, installed explicitly in CI workflows; detected via pkg-config then `find_library`; behind `DATADOG_WITH_SYSTEMD`) — not a vcpkg port: the vcpkg `libsystemd` port fails to build on the CI runner images (libxcrypt system requirements), and libsystemd is a host library anyway | `sd_journal_send` native journald backend (doc 04) |

`boost-property-tree` is only needed if we add the INI/JSON fallback parser; not required by the
primary design.

## Naming and style

- Namespaces: `datadog` for the core API; `datadog::plugins::<name>` inside plugins.
- Files: snake_case (`plugin_registry.cpp`, `plugin_registry.hpp`); one class per file where
  practical; headers use `#pragma once`.
- C++26, `-Wall -Wextra -Wpedantic -Wconversion -Werror ...` as already configured; tabs in
  C++ sources, 2 spaces in Markdown (see `.editorconfig`).
- Public headers carry brief Doxygen comments (the API docs are generated with Doxygen, see
  `DATADOG_BUILD_DOCS`).
- Tests: one `test_<target>.cpp` per target, GTest, colocated; every new behavior gets a test;
  build and test with `cmake --workflow --preset dev` (and the sanitizer presets in CI).
- The `dev-cfi` preset passes `-fsanitize-cfi-cross-dso`: the plugin ABI invokes `std::function`
  targets (`field_view` get/set) across DSO boundaries, and with thin LTO + hidden visibility
  cross-DSO CFI needs canonical (typeinfo-name-based) type hashes or every such call is rejected.
- `cmake/cfi-ignorelist.txt` limits `cfi-unrelated-cast` exceptions to libstdc++'s
  `__aligned_buffer::_M_ptr` (raw storage before construction) and Boost.JSON's
  `default_resource::get` (singleton storage from the uninstrumented vcpkg library).
  The same missing metadata requires `cfi-icall`/`cfi-nvcall`/`cfi-vcall` exceptions, scoped by
  **call-site source file** (never by type, so project-created objects keep the check):
  `boost::container::pmr::memory_resource` by type for its allocator calls, and
  `bits/shared_ptr_base.h`, `boost/smart_ptr/detail/*`,
  `boost/asio/detail/impl/service_registry.ipp`, `boost/log/sinks/sink.hpp`,
  `boost/system/detail/error_category.hpp` and `boost/system/detail/error_code.hpp` (the
  `error_code::message()` virtual call on the libboost_system singleton),
  `boost/log/utility/type_dispatch/type_dispatcher.hpp` (formatter function pointers stored by
  libboost_log), `boost/any.hpp` (both the placeholder vtable walk and the `any_cast`
  base-to-derived cast on values stored by libboost_program_options), and the CLI parser files
  `datadogd/cli.cpp` / `datadogctl/cli.cpp` (the `what()` virtual call on a
  `boost::program_options::error` whose vtable comes from the uninstrumented
  libboost_program_options). `boost::any::placeholder` / `boost::anys::detail::placeholder` are
  additionally scoped by type because some of their call sites are reported with an unknown file;
  the concrete placeholders are instantiated only inside uninstrumented libraries, so the type
  scoping cannot hide a project-created object. All other types retain these call checks;
  indirect call checks and cross-DSO CFI remain enabled.
- clang-tidy's `HeaderFilterRegex` is `.*datadog/(src|include)/.*`: only project files are linted;
  third-party headers (vcpkg/system Boost) are not ours to fix. Additionally,
  `clang-analyzer-core.CallAndMessage` and `clang-analyzer-core.NullDereference` are disabled in
  `.clang-tidy`: the clang static analyzer cannot model the heap-allocated coroutine frame, so
  every `co_await` in a Boost.Asio `awaitable` coroutine reports false positives inside
  `boost/asio/impl/awaitable.hpp`, and analyzer diagnostics bypass the header filters (verified on
  clang 21/23). All other analyzer checks remain enabled.
- `cmake/tsan-suppressions.txt` names the exact Boost.Log symbols of the asynchronous-sink
  queue handoff whose synchronization uses uninstrumented `boost::atomic` inline assembly
  (`intrusive_ptr` refcount swap/bool/release, `record_view::public_data::destroy`,
  `attribute_value` dispatch/teardown, `threadsafe_queue` node deallocation) — a genuine
  `datadog::` race is still reported (verified with a control race).
- The `dev-msan` preset adds `-fno-sanitize-memory-use-after-dtor` and the binaries call
  `std::_Exit` at the end of `main` only when compiled under MSan: with vcpkg's uninstrumented
  libboost_log, Boost.Exception's static `exception_ptr` objects report
  use-of-uninitialized-value at load (`copy_boost_exception`, fixed by the flag) and at exit
  (`sp_counted_base::destroy`, reading memory written by the uninstrumented library) — known
  false positives of uninstrumented dependencies, which MSan cannot suppress (it has no
  suppression mechanism for uninit reports). Skipping static destruction avoids the exit-path
  one while `MSAN_OPTIONS=halt_on_error=1` stays strict for every genuine report during
  execution, so the smoke tests keep real MSan coverage. For the same reason, a bare
  `--help`/`--version` (the only command-line argument) is handled by `early_flag_of` before
  Boost.Program_options runs: the MSan smoke tests (`datadogd --version`, `datadogctl --help`)
  therefore never call into the uninstrumented `libboost_program_options`.
