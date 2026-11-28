// include/datadog/severity.hpp
// Log severity levels shared by the daemon and all plugins (doc 04). Lives in its own header
// (not logging.hpp) because common_config in config.hpp holds a log_level field.

#pragma once

#include <boost/describe/enum.hpp>
#include <boost/describe/enum_from_string.hpp>
#include <boost/describe/enum_to_string.hpp>

#include <cstdint>
#include <optional>
#include <ostream>
#include <string_view>

namespace datadog {

/// Log severity, ordered from most to least verbose (doc 04).
enum class severity : std::uint8_t { trace, debug, info, warning, error, critical };

// Described in the same namespace as the enum so that ADL finds the descriptor function.
BOOST_DESCRIBE_ENUM(severity, trace, debug, info, warning, error, critical)

/// Name of a severity level, e.g. "info". Returns "unknown" for undescribed values.
inline std::string_view to_string(severity level) noexcept {
	// char const* converts implicitly to std::string_view; no raw-pointer local (AGENTS.md).
	return boost::describe::enum_to_string(level, "unknown");
}

/// Parses a severity name ("trace".."critical"), case-sensitive. Empty when unknown.
inline std::optional<severity> parse_severity(std::string_view name) noexcept {
	severity level{};
	if (boost::describe::enum_from_string(name, level)) {
		return level;
	}
	return std::nullopt;
}

/// Streams a severity as its name (used by Boost.Log formatters, doc 04).
inline std::ostream &operator<<(std::ostream &stream, severity level) {
	return stream << to_string(level);
}

} // namespace datadog
