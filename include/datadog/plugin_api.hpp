// include/datadog/plugin_api.hpp
// Plugin ABI: the boundary between the daemon and a plugin .so (doc 02). Both sides are built
// with the same toolchain against the same libdatadog_core.so, so the C++ types below cross the
// boundary safely.

#pragma once

#include <datadog/api.hpp>
#include <datadog/config.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace datadog {

/// ABI version of the plugin interface. A plugin whose descriptor carries a different version
/// is rejected at load time with a clear error (doc 02). Bumped on every change to the layout
/// of types crossing the plugin boundary (plugin_descriptor callbacks, component, config_ref,
/// config_schema, field_view, ...): v2 made the config names owned strings and added
/// field_view::validate.
inline constexpr std::uint32_t kPluginAbiVersion = 2;

/// A running component instantiated from a plugin (doc 02, doc 06). The manager co_spawns
/// run() on the component's strand and stops it through the cancellation signal (doc 05).
class DATADOG_API component {
  public:
	// Out-of-line (plugin_api.cpp) so the vtable and typeinfo are exported from
	// libdatadog_core.so exactly once.
	virtual ~component() = 0;

	component() = default;

	// Polymorphic base: not copyable nor movable.
	component(const component &) = delete;
	component &operator=(const component &) = delete;
	component(component &&) = delete;
	component &operator=(component &&) = delete;

	/// Unique component name ("name" parameter or "<plugin>#<n>", doc 06).
	[[nodiscard]] virtual std::string_view component_name() const noexcept = 0;
	/// Name of the plugin this component was created from.
	[[nodiscard]] virtual std::string_view plugin_name() const noexcept = 0;
	/// Type-erased access to the live configuration (doc 03). The component caches the
	/// config_ref built at creation time, so this is a plain reference return.
	[[nodiscard]] virtual const config_ref &config() noexcept = 0;
	/// Main coroutine of the component, co_spawn'd by the manager on its strand (doc 05).
	virtual auto run() -> boost::asio::awaitable<void> = 0;
};

/// Parameters handed to the plugin factory when instantiating a component (doc 02).
struct create_params {
	std::string component_name;
	config_params params;
	/// Strand dedicated to this component (doc 05); all of its asynchronous work runs on it.
	boost::asio::any_io_executor executor;
};

/// The single symbol exported by every plugin .so (doc 02):
/// ```cpp
/// extern "C" BOOST_SYMBOL_EXPORT const datadog::plugin_descriptor kDatadogPlugin = {...};
/// ```
/// std::function callbacks instead of raw function pointers (AGENTS.md forbids raw pointers).
struct plugin_descriptor {
	std::string_view name; ///< plugin name, e.g. "foo" -> libfoo.so
	std::uint32_t abi_version;
	std::function<config_schema()> describe_config; ///< config schema (doc 03)
	std::function<std::unique_ptr<component>(const create_params &)> create; ///< factory
};

} // namespace datadog
