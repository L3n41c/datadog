// include/datadog/plugin_registry.hpp
// Plugin registry: loads plugin shared libraries on demand through Boost.Dll and unloads them
// when the last handle is released (doc 02). Not thread-safe: like the rest of the control
// plane, it is only used from the control strand (doc 05).

#pragma once

#include <datadog/api.hpp>
#include <datadog/config.hpp>
#include <datadog/plugin_api.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace datadog {

/// Name of the single symbol every plugin .so exports (doc 02).
inline constexpr std::string_view kPluginDescriptorSymbol = "kDatadogPlugin";

/// Why a plugin_registry::load() call failed (doc 02).
enum class plugin_error_code : std::uint8_t {
	invalid_name,       ///< characters outside [A-Za-z0-9_-] (path-traversal guard, the name comes
	                    ///< from the config file)
	not_found,          ///< no lib<name>.so in any directory of the search path
	untrusted_location, ///< the library file or its directory is writable by group/other
	load_failed,        ///< the library file exists but could not be loaded
	missing_descriptor, ///< the library does not export kPluginDescriptorSymbol
	abi_mismatch,       ///< descriptor abi_version differs from kPluginAbiVersion
	name_mismatch,      ///< descriptor name differs from the requested plugin name
};

/// A plugin load error: machine-readable code + human-readable message.
struct plugin_error {
	plugin_error_code code;
	std::string message;
};

/// "invalid_name", "not_found", ...
[[nodiscard]] DATADOG_API std::string_view to_string(plugin_error_code code) noexcept;

/// "abi_mismatch: plugin 'foo' ..."
[[nodiscard]] DATADOG_API std::string to_string(const plugin_error &error);

/// A plugin name is valid when non-empty and made only of [A-Za-z0-9_-], so that lib<name>.so
/// can never escape the plugin directory.
[[nodiscard]] DATADOG_API bool is_valid_plugin_name(std::string_view name) noexcept;

/// Maps plugin names to their loaded library (doc 02). load() dlopen's lib<name>.so on first
/// use (via Boost.Dll, never directly); the returned shared_ptr is the refcounted handle that
/// keeps the library loaded, so dlclose happens exactly when the last copy of the handle — the
/// registry's one plus the ones held by live components — is destroyed.
class DATADOG_API plugin_registry {
  public:
	explicit plugin_registry(std::vector<std::filesystem::path> search_path);
	~plugin_registry() = default;

	plugin_registry(const plugin_registry &) = delete;
	plugin_registry &operator=(const plugin_registry &) = delete;
	plugin_registry(plugin_registry &&) = delete;
	plugin_registry &operator=(plugin_registry &&) = delete;

	/// Search path resolution order (doc 02): the colon-separated `plugin_path` key of the
	/// reserved [core] section, then the colon-separated DATADOG_PLUGIN_PATH value, then the
	/// compiled-in default <install-prefix>/lib/datadog/plugins. The env value is an explicit
	/// parameter so the resolution is a pure function of its inputs.
	[[nodiscard]] static std::vector<std::filesystem::path>
	resolve_search_path(const config_params &core_params,
	                    std::optional<std::string_view> env_plugin_path);

	/// Same, reading DATADOG_PLUGIN_PATH from the process environment.
	[[nodiscard]] static std::vector<std::filesystem::path>
	resolve_search_path(const config_params &core_params);

	/// Loads lib<name>.so from the first search-path directory containing it and returns the
	/// exported descriptor as a refcounted handle. Loading an already-loaded plugin returns
	/// the same handle (one dlopen per plugin). Every component of the candidate's absolute
	/// path must be a non-symlink owned by root or the effective user, and not writable by
	/// group/other — except a sticky directory (e.g. /tmp), which may be group/other-writable
	/// since only an entry's owner can replace it there (CWE-829 hardening: in production the
	/// plugin directory is root-owned, and the config file that selects it is root-owned too).
	/// The descriptor's ABI version and name are checked; any failure leaves the registry
	/// unchanged.
	[[nodiscard]] std::expected<std::shared_ptr<const plugin_descriptor>, plugin_error>
	load(std::string_view name);

	/// Drops the registry's handle for the plugin. Idempotent. The library is dlclose'd only
	/// when no other handle copy (e.g. held by a live component) remains.
	void release(std::string_view name);

	/// The approved-plugin allowlist (CWE-829): the names of every lib<name>.so physically
	/// installed in the search-path directories. Callers check membership BEFORE load() so a
	/// config/IPC-supplied name is authorized against the trusted, root-owned plugin directory
	/// — not merely charset-validated — before any library is opened.
	[[nodiscard]] std::vector<std::string> installed_plugins() const;

	[[nodiscard]] bool is_loaded(std::string_view name) const;
	[[nodiscard]] std::size_t loaded_count() const noexcept;

  private:
	std::vector<std::filesystem::path> search_path_;
	std::unordered_map<std::string, std::shared_ptr<const plugin_descriptor>> loaded_;
};

} // namespace datadog
