// src/datadogctl/cli.hpp — command line and client logic of datadogctl (doc 07): subcommands
// mapped to the IPC commands, pretty-printed output. Internal to the datadogctl executable (and
// its test), not installed.

#pragma once

#include <datadog/ipc.hpp>

#include <boost/json/value.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace datadog::ctl {

/// One parsed datadogctl invocation (doc 07).
struct cli_options {
	bool help = false;
	bool version = false;
	std::filesystem::path socket_path{std::string(kDefaultSocketPath)};
	std::string command;                             ///< one of the doc 07 commands
	boost::json::value args = boost::json::object{}; ///< the request "args" object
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
/// Boost.Program_options (doc 07): global --socket, then the subcommand and its arguments
/// (`load <plugin> [key: value ...]`, with `name: <value>` selecting the explicit component
/// name).
[[nodiscard]] std::expected<cli_options, std::string>
parse_cli(const std::vector<std::string> &args);

/// Formats a successful response result for stdout (doc 07): `list` as a table, `dump` and
/// `schema` pretty-printed JSON, a string value bare, null as "ok", anything else compact.
[[nodiscard]] std::string format_result(const std::string &command,
                                        const boost::json::value &result);

/// Sends one command to the daemon (doc 05: datadogctl's own io_context, one co_spawn'd
/// coroutine) and prints the response; returns the process exit code (0 on ok:true, 1 on error,
/// doc 07).
[[nodiscard]] int run(const cli_options &options);

} // namespace datadog::ctl
