// include/datadog/config_grammar.hpp
// Boost.Spirit X3 parser for the two-level configuration file (doc 03) and for single values
// (the value grammar is reused by the IPC `set` command). Errors carry a 1-based line/column.

#pragma once

#include <datadog/api.hpp>
#include <datadog/config.hpp>

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace datadog {

/// One `[plugin]` section of a configuration file (doc 03): the plugin name from the header,
/// the derived component name and the ordered parameters of the body. The reserved `name`
/// parameter is consumed by the parser (it becomes component_name) and is not part of params.
struct config_section {
	std::string plugin;
	std::string component_name; ///< `name` parameter if present, else `<plugin>#<n>` (doc 06)
	config_params params;
};

/// Result of parsing a configuration file: the reserved `[core]` section (empty when the file
/// has none) and the component sections in file order, `[core]` excluded.
struct config_tree {
	config_params core;
	std::vector<config_section> sections;
};

/// A configuration parse/validation error with a 1-based line and column (doc 03).
struct config_error {
	std::size_t line = 1;
	std::size_t column = 1;
	std::string message;
};

/// Compiler-style "line:column: message".
[[nodiscard]] inline std::string to_string(const config_error &error) {
	return std::to_string(error.line) + ":" + std::to_string(error.column) + ": " + error.message;
}

/// Parses a whole configuration file (doc 03 grammar). Duplicate keys, a second `[core]`
/// section and duplicate component names are errors, reported with line/column.
[[nodiscard]] DATADOG_API std::expected<config_tree, config_error>
parse_config(std::string_view text);

/// Parses a single configuration value — the value grammar of doc 03, reused by the IPC `set`
/// command. The whole input must be exactly one value (surrounding whitespace and comments are
/// allowed).
[[nodiscard]] DATADOG_API std::expected<config_value, config_error>
parse_value(std::string_view text);

} // namespace datadog
