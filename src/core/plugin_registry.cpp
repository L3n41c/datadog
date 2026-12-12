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
#include <cerrno>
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

// POSIX stat/lstat/geteuid for the plugin trust check. glibc declares them via bits headers,
// hence the local NOLINTs (misc-include-cleaner); the C API takes null-terminated paths, which
// is the unavoidable C boundary here (AGENTS.md forbids raw pointers elsewhere).
// NOLINTNEXTLINE(misc-include-cleaner)
#include <sys/stat.h>
// NOLINTNEXTLINE(misc-include-cleaner)
#include <sys/types.h>
// NOLINTNEXTLINE(misc-include-cleaner)
#include <unistd.h>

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

/// Checks one component of the plugin path: no symlinks anywhere, owned by root or by the
/// effective user, and not writable by group/other. A directory may be group/other-writable only
/// when sticky (S_ISVTX, e.g. /tmp) — in a sticky directory only the entry's owner can replace it.
[[nodiscard]] std::optional<std::string> check_trusted_component(const std::string &what,
                                                                 const struct stat &stat_info) {
	if (S_ISLNK(stat_info.st_mode) != 0) {
		return "'" + what + "' is a symlink";
	}
	if (stat_info.st_uid != 0 && stat_info.st_uid != ::geteuid()) {
		std::string message = "'" + what + "' is not owned by root or the effective user (uid ";
		message += std::to_string(stat_info.st_uid);
		message += ')';
		return message;
	}
	constexpr auto writable_by_group_or_other = static_cast<mode_t>(S_IWGRP | S_IWOTH);
	const bool sticky_directory =
	    S_ISDIR(stat_info.st_mode) != 0 && (stat_info.st_mode & S_ISVTX) != 0;
	if ((stat_info.st_mode & writable_by_group_or_other) != 0 && !sticky_directory) {
		return "'" + what + "' is writable by group/other";
	}
	return std::nullopt;
}

/// A plugin is loaded only from a trusted location (CWE-829 hardening): every component of the
/// candidate's absolute path — not just the immediate parent — must be a non-symlink owned by
/// root or the effective user, and not group/other-writable (unless a sticky directory). In
/// production the plugin tree is root-owned and the config file that selects the search path is
/// root-owned too. Returns an error message when the location is not trusted.
///
/// Note: Boost.Dll loads by pathname, so a check-then-load race cannot be fully closed without
/// openat2; with a root-owned plugin tree only root could win that race, which is already trusted.
[[nodiscard]] std::optional<std::string> check_trusted_location(const std::filesystem::path &file) {
	// std::error_code instead of strerror(): strerror() returns a static buffer and is MT-unsafe
	// (concurrency-mt-unsafe).
	const auto errno_message = [](int err) {
		return std::error_code(err, std::generic_category()).message();
	};
	std::error_code resolve_ec;
	const auto absolute = std::filesystem::absolute(file, resolve_ec);
	if (resolve_ec) {
		return "cannot resolve '" + file.string() + "': " + resolve_ec.message();
	}
	std::filesystem::path component;
	for (const auto &part : absolute) {
		component /= part;
		struct stat component_stat{};
		if (::lstat(component.c_str(), &component_stat) != 0) {
			return "cannot stat '" + component.string() + "': " + errno_message(errno);
		}
		if (const auto problem = check_trusted_component(component.string(), component_stat);
		    problem) {
			return problem;
		}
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
		// The logical name gets the explicit "lib" prefix before decorate() applies the platform
		// suffix: decorate() does not add a second "lib" when the filename already starts with it,
		// so decorate(dir / key) would probe the wrong file for a plugin named "lib...". The
		// candidate is fully decorated, so it is loaded as-is with default_mode.
		const auto candidate = boost::dll::shared_library::decorate(dir / ("lib" + key));
		std::error_code load_ec;
		// symlink_status (lstat) does not follow symlinks: a symlinked candidate is rejected as
		// untrusted even when dangling (exists() would follow it and report it as absent).
		const auto link_type = std::filesystem::symlink_status(candidate, load_ec).type();
		if (load_ec == std::errc::no_such_file_or_directory) {
			continue; // absent (symlink_status reports ENOENT, unlike exists())
		}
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
		if (link_type == std::filesystem::file_type::symlink) {
			std::string message = "plugin '" + key + "': '" + candidate.string();
			message += "' is a symlink";
			return std::unexpected(plugin_error{
			    .code = plugin_error_code::untrusted_location,
			    .message = std::move(message),
			});
		}
		if (link_type == std::filesystem::file_type::not_found ||
		    link_type == std::filesystem::file_type::none) {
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
		// no-dd-sa:datadog/cpp-supplychain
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

std::vector<std::string> plugin_registry::installed_plugins() const {
	// The allowlist is the set of lib<name>.so files physically present in the search-path
	// directories (each entry individually trust-checked at load time, doc 02). Directory
	// iteration errors are skipped: load() will report them precisely if the plugin is asked
	// for.
	std::vector<std::string> names;
	for (const auto &dir : search_path_) {
		std::error_code iter_error;
		for (const auto &entry : std::filesystem::directory_iterator(dir, iter_error)) {
			if (iter_error) {
				break;
			}
			const auto &filename = entry.path().filename().string();
			// Inverse of the "lib" + name + suffix decoration done in load().
			if (filename.starts_with("lib") && filename.ends_with(".so")) {
				names.push_back(filename.substr(3, filename.size() - 3 - 3));
			}
		}
	}
	std::ranges::sort(names);
	names.erase(std::ranges::unique(names).begin(), names.end());
	return names;
}

bool plugin_registry::is_loaded(std::string_view name) const {
	return loaded_.contains(std::string(name));
}

std::size_t plugin_registry::loaded_count() const noexcept { return loaded_.size(); }

} // namespace datadog
