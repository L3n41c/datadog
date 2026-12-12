// src/datadogd/cli.hpp — command line of the datadogd daemon (doc 07): --help / --version /
// --config only, all business configuration lives in the config file. Internal to the datadogd
// executable (and its test), not installed.

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace datadog::daemon {

/// Default config file when --config is absent (doc 07).
inline constexpr std::string_view kDefaultConfigPath = "/etc/datadog/datadog.conf";

/// Parsed datadogd command line (doc 07).
struct cli_options {
	bool help = false;
	bool version = false;
	std::filesystem::path config_file{std::string(kDefaultConfigPath)};
};

/// The bare --help / --version fast path (doc 07): when one of these flags is the ONLY argument,
/// main handles it before Boost.Program_options, so the smoke binaries under MSan never call into
/// the uninstrumented po library (same rule as the _Exit guards in main, docs/08).
enum class early_flag : std::uint8_t { none, help, version };

/// Detects the fast path: exactly one argument, --help/-h or --version/-v.
[[nodiscard]] early_flag early_flag_of(const std::vector<std::string> &args);

/// Usage text printed by --help.
[[nodiscard]] std::string_view usage_text();

/// Parses the command line (already split into argv-style strings by main) with
/// Boost.Program_options (doc 07). Unknown options and positional arguments are errors; the
/// message is printed together with usage_text() by the caller.
[[nodiscard]] std::expected<cli_options, std::string>
parse_cli(const std::vector<std::string> &args);

} // namespace datadog::daemon
