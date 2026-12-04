// src/core/detail/log_formatters.hpp
// Boost.Log record formatters and attribute extraction helpers, as lambda formatters (no phoenix
// expression operators, which misc-include-cleaner cannot attribute to their header).

#pragma once

#include <datadog/severity.hpp>

#include <boost/date_time/posix_time/ptime.hpp>
#include <boost/date_time/posix_time/time_formatters.hpp>
#include <boost/log/attributes/attribute_name.hpp>
#include <boost/log/attributes/attribute_value.hpp>
#include <boost/log/attributes/attribute_value_set.hpp>
#include <boost/log/core/record_view.hpp>
#include <boost/log/expressions/formatter.hpp>
#include <boost/log/utility/formatting_ostream_fwd.hpp>

#include <string>

namespace datadog::detail {

/// Extracts an attribute value from a record's value set, falling back when absent.
template <typename T>
[[nodiscard]] T extract_attr(const boost::log::attribute_value_set &values,
                             const boost::log::attribute_name &name, T fallback) {
	const auto found = values.find(name);
	if (found == values.end()) {
		return fallback;
	}
	return found->second.extract_or_default(fallback);
}

/// The record's Severity attribute (trace when absent).
[[nodiscard]] inline severity record_severity(const boost::log::record_view &record) {
	return extract_attr<severity>(record.attribute_values(), boost::log::attribute_name("Severity"),
	                              severity::trace);
}

/// The record's Channel attribute (empty when absent).
[[nodiscard]] inline std::string record_channel(const boost::log::record_view &record) {
	return extract_attr<std::string>(record.attribute_values(),
	                                 boost::log::attribute_name("Channel"), {});
}

/// Text format shared by the stderr, file and syslog backends: [TimeStamp] [Severity]
/// [Channel] Message (doc 04).
[[nodiscard]] inline boost::log::formatter make_text_formatter() {
	return [](const boost::log::record_view &record, boost::log::formatting_ostream &stream) {
		const auto &values = record.attribute_values();
		const auto timestamp = extract_attr<boost::posix_time::ptime>(
		    values, boost::log::attribute_name("TimeStamp"), {});
		stream << "[" << boost::posix_time::to_iso_extended_string(timestamp) << "]"
		       << " [" << record_severity(record) << "]"
		       << " [" << record_channel(record) << "] "
		       << extract_attr<std::string>(values, boost::log::attribute_name("Message"), {});
	};
}

/// Formatter of the journald backend: MESSAGE is the bare message; PRIORITY and COMPONENT are
/// sent as separate structured journal fields (doc 04).
[[nodiscard]] inline boost::log::formatter make_message_formatter() {
	return [](const boost::log::record_view &record, boost::log::formatting_ostream &stream) {
		stream << extract_attr<std::string>(record.attribute_values(),
		                                    boost::log::attribute_name("Message"), {});
	};
}

} // namespace datadog::detail
