// src/core/plugin_registry.cpp
// Plugin registry implementation: Boost.Dll wraps dlopen/dlsym/dlclose; they are never called
// directly anywhere in the project (doc 02).

#include <datadog/plugin_registry.hpp>

#include <datadog/config.hpp>
#include <datadog/paths.h>
#include <datadog/plugin_api.hpp>

// std::filesystem instead of boost::filesystem inside Boost.Dll (this TU only; the public header
// above exposes no Boost.Dll type).
#define BOOST_DLL_USE_STD_FS
#include <boost/dll/import.hpp>
#include <boost/dll/shared_library.hpp>
#include <boost/dll/shared_library_load_mode.hpp>

#include <algorithm>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace datadog {
namespace {

/// Splits a colon-separated path list (doc 02), skipping empty segments ("/a::/b:" -> /a, /b).
[[nodiscard]] std::vector<std::filesystem::path> split_path_list(std::string_view list) {
	std::vector<std::filesystem::path> result;
	std::size_t start = 0;
	while (start < list.size()) {
		const auto colon = list.find(':', start);
		const auto segment =
		    list.substr(start, colon == std::string_view::npos ? colon : colon - start);
		if (!segment.empty()) {
			result.emplace_back(segment);
		}
		if (colon == std::string_view::npos) {
			break;
		}
		start = colon + 1;
	}
	return result;
}

/// Joins the search path for error messages.
[[nodiscard]] std::string join_dirs(const std::vector<std::filesystem::path> &dirs) {
	std::string result;
	for (const auto &dir : dirs) {
		if (!result.empty()) {
			result += ", ";
		}
		result += dir.string();
	}
	return result;
}

/// A plugin is loaded only from a trusted location: the library file must not be a symlink and
/// neither it nor its directory may be writable by group or other (CWE-829 hardening — in
/// production both are root-owned, and the config file that selects the search path is
/// root-owned too). Returns an error message when the location is not trusted.
[[nodiscard]] std::optional<std::string> check_trusted_location(const std::filesystem::path &file) {
	constexpr auto writable_by_group_or_other =
	    std::filesystem::perms::group_write | std::filesystem::perms::others_write;
	std::error_code stat_ec;
	if (std::filesystem::symlink_status(file, stat_ec).type() ==
	    std::filesystem::file_type::symlink) {
		return "'" + file.string() + "' is a symlink";
	}
	const auto file_perms = std::filesystem::status(file, stat_ec).permissions();
	if (stat_ec) {
		return "cannot stat '" + file.string() + "': " + stat_ec.message();
	}
	if ((file_perms & writable_by_group_or_other) != std::filesystem::perms::none) {
		return "'" + file.string() + "' is writable by group/other";
	}
	const auto dir = file.parent_path();
	const auto dir_perms = std::filesystem::status(dir, stat_ec).permissions();
	if (stat_ec) {
		return "cannot stat '" + dir.string() + "': " + stat_ec.message();
	}
	if ((dir_perms & writable_by_group_or_other) != std::filesystem::perms::none) {
		return "directory '" + dir.string() + "' is writable by group/other";
	}
	return std::nullopt;
}

/// Reads DATADOG_PLUGIN_PATH. The POSIX getenv() C API returns a raw pointer; it is confined to
/// this single helper (the unavoidable C API boundary — AGENTS.md forbids raw pointers
/// elsewhere). The daemon never calls setenv, so reading the environment is safe; getenv is
/// flagged MT-unsafe only with respect to concurrent setenv (concurrency-mt-unsafe).
[[nodiscard]] std::optional<std::string> plugin_path_from_env() {
	// NOLINTNEXTLINE(concurrency-mt-unsafe)
	const auto *raw_value = std::getenv("DATADOG_PLUGIN_PATH");
	if (raw_value == nullptr || *raw_value == '\0') {
		return std::nullopt;
	}
	return std::string{raw_value};
}

} // namespace

std::string_view to_string(plugin_error_code code) noexcept {
	switch (code) {
	case plugin_error_code::invalid_name:
		return "invalid_name";
	case plugin_error_code::not_found:
		return "not_found";
	case plugin_error_code::untrusted_location:
		return "untrusted_location";
	case plugin_error_code::load_failed:
		return "load_failed";
	case plugin_error_code::missing_descriptor:
		return "missing_descriptor";
	case plugin_error_code::abi_mismatch:
		return "abi_mismatch";
	case plugin_error_code::name_mismatch:
		return "name_mismatch";
	}
	return "unknown";
}

std::string to_string(const plugin_error &error) {
	return std::string(to_string(error.code)) + ": " + error.message;
}

bool is_valid_plugin_name(std::string_view name) noexcept {
	// Explicit ASCII ranges, not std::isalnum: the classification must not depend on the locale.
	return !name.empty() && std::ranges::all_of(name, [](char chr) {
		const auto byte = static_cast<unsigned char>(chr);
		return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
		       (byte >= '0' && byte <= '9') || chr == '_' || chr == '-';
	});
}

plugin_registry::plugin_registry(std::vector<std::filesystem::path> search_path)
    : search_path_(std::move(search_path)) {}

std::vector<std::filesystem::path>
plugin_registry::resolve_search_path(const config_params &core_params,
                                     std::optional<std::string_view> env_plugin_path) {
	for (const auto &[key, value] : core_params) {
		if (key == "plugin_path" && std::holds_alternative<std::string>(value)) {
			return split_path_list(std::get<std::string>(value));
		}
	}
	if (env_plugin_path.has_value() && !env_plugin_path->empty()) {
		return split_path_list(*env_plugin_path);
	}
	return {kDefaultPluginDir};
}

std::vector<std::filesystem::path>
plugin_registry::resolve_search_path(const config_params &core_params) {
	const auto env_value = plugin_path_from_env();
	std::optional<std::string_view> env_plugin_path;
	if (env_value.has_value()) {
		// env_value outlives the call below, so the view is valid during resolution.
		env_plugin_path = std::string_view{*env_value};
	}
	return resolve_search_path(core_params, env_plugin_path);
}

std::expected<std::shared_ptr<const plugin_descriptor>, plugin_error>
plugin_registry::load(std::string_view name) {
	if (!is_valid_plugin_name(name)) {
		std::string message = "invalid plugin name '" + std::string(name);
		message += "': only [A-Za-z0-9_-] are allowed";
		return std::unexpected(plugin_error{
		    .code = plugin_error_code::invalid_name,
		    .message = std::move(message),
		});
	}
	const std::string key{name};
	const auto existing = loaded_.find(key);
	if (existing != loaded_.end()) {
		return existing->second;
	}
	// Boost.Dll's has()/import_symbol take a null-terminated name: the string_view constant is
	// backed by a string literal, so this copy is only for the overload resolution.
	const std::string symbol_name{kPluginDescriptorSymbol};
	for (const auto &dir : search_path_) {
		// decorate() applies the platform decorations (lib<name>.so on Linux), so the candidate
		// is loaded as-is with default_mode — append_decorations would decorate it a second time.
		const auto candidate = boost::dll::shared_library::decorate(dir / key);
		std::error_code load_ec;
		const bool candidate_exists = std::filesystem::exists(candidate, load_ec);
		if (load_ec) {
			// A failed probe (e.g. permission denied) is an error, not "absent": silently
			// continuing would misreport it as not_found and could bypass a higher-priority
			// directory in favor of a lower-priority plugin.
			std::string message = "plugin '" + key + "': cannot probe '" + candidate.string();
			message += "': " + load_ec.message();
			return std::unexpected(plugin_error{
			    .code = plugin_error_code::load_failed,
			    .message = std::move(message),
			});
		}
		if (!candidate_exists) {
			continue;
		}
		if (const auto trust_error = check_trusted_location(candidate); trust_error.has_value()) {
			std::string message = "plugin '" + key + "': " + *trust_error;
			return std::unexpected(plugin_error{
			    .code = plugin_error_code::untrusted_location,
			    .message = std::move(message),
			});
		}
		boost::dll::shared_library lib;
		lib.load(candidate, boost::dll::load_mode::default_mode, load_ec);
		if (load_ec) {
			std::string message = "plugin '" + key + "': cannot load '" + candidate.string();
			message += "': " + load_ec.message();
			return std::unexpected(plugin_error{
			    .code = plugin_error_code::load_failed,
			    .message = std::move(message),
			});
		}
		if (!lib.has(symbol_name)) {
			std::string message = "plugin '" + key + "': '" + candidate.string();
			message += "' does not export " + symbol_name;
			return std::unexpected(plugin_error{
			    .code = plugin_error_code::missing_descriptor,
			    .message = std::move(message),
			});
		}
		// import_symbol returns a refcounted handle: the library stays loaded until the last
		// copy of the handle (the registry's plus the ones held by live components) is destroyed.
		auto handle = boost::dll::import_symbol<const plugin_descriptor>(lib, symbol_name);
		if (handle->abi_version != kPluginAbiVersion) {
			std::string message = "plugin '" + key + "': ABI version ";
			message += std::to_string(handle->abi_version);
			message += " does not match the core ABI version ";
			message += std::to_string(kPluginAbiVersion);
			return std::unexpected(plugin_error{
			    .code = plugin_error_code::abi_mismatch,
			    .message = std::move(message),
			});
		}
		if (handle->name != name) {
			std::string message = "plugin '" + key + "': descriptor name '";
			message += handle->name;
			message += "' does not match the requested name";
			return std::unexpected(plugin_error{
			    .code = plugin_error_code::name_mismatch,
			    .message = std::move(message),
			});
		}
		loaded_.emplace(key, handle);
		return handle;
	}
	std::string message = "plugin '" + key + "' not found (searched: ";
	message += join_dirs(search_path_);
	message += ')';
	return std::unexpected(
	    plugin_error{.code = plugin_error_code::not_found, .message = std::move(message)});
}

void plugin_registry::release(std::string_view name) {
	// Drops the registry's handle; dlclose happens when the last handle copy is destroyed.
	loaded_.erase(std::string(name));
}

bool plugin_registry::is_loaded(std::string_view name) const {
	return loaded_.contains(std::string(name));
}

std::size_t plugin_registry::loaded_count() const noexcept { return loaded_.size(); }

} // namespace datadog
