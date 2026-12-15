// src/core/config.cpp
// Non-template parts of config.hpp: value formatting and JSON dump (doc 03).

#include <datadog/config.hpp>

#include <boost/json/array.hpp>
#include <boost/json/object.hpp>
#include <boost/json/string_view.hpp>
#include <boost/url/parse.hpp>
#include <boost/url/url.hpp>

#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace datadog {

namespace {

/// Duration as its largest whole unit: 20s, 1500ms, 2h, 42ns...
std::string format_duration(std::chrono::nanoseconds duration) {
	using namespace std::chrono;
	const std::int64_t count = duration.count();
	if (count == 0) {
		return "0s";
	}
	const std::array units{
	    std::pair{duration_cast<nanoseconds>(hours{1}).count(), "h"},
	    std::pair{duration_cast<nanoseconds>(minutes{1}).count(), "m"},
	    std::pair{duration_cast<nanoseconds>(seconds{1}).count(), "s"},
	    std::pair{duration_cast<nanoseconds>(milliseconds{1}).count(), "ms"},
	    std::pair{duration_cast<nanoseconds>(microseconds{1}).count(), "us"},
	    std::pair{duration_cast<nanoseconds>(nanoseconds{1}).count(), "ns"},
	};
	for (const auto &[unit_count, unit_name] : units) {
		if (count % unit_count == 0) {
			return std::to_string(count / unit_count) + unit_name;
		}
	}
	return std::to_string(count) + "ns"; // unreachable: ns divides every count
}

/// Textual form of one scalar alternative (never an array: arrays are handled by the caller).
template <typename Raw> std::string format_scalar(const Raw &raw) {
	using raw_type = std::decay_t<Raw>;
	if constexpr (std::is_same_v<raw_type, std::monostate>) {
		return "";
	} else if constexpr (std::is_same_v<raw_type, bool>) {
		return raw ? "true" : "false";
	} else if constexpr (std::is_same_v<raw_type, std::int64_t>) {
		return std::to_string(raw);
	} else if constexpr (std::is_same_v<raw_type, double>) {
		// Fixed notation keeps the output inside the config grammar's `real` production (no
		// scientific notation); to_chars without precision gives the shortest fixed
		// representation that round-trips. 1200 chars cover the worst-case fixed double.
		constexpr std::size_t text_buffer_size = 1200;
		std::array<char, text_buffer_size> buffer{};
		const auto result =
		    std::to_chars(buffer.data(), buffer.end(), raw, std::chars_format::fixed);
		std::string text(buffer.data(), result.ptr);
		// Keep a decimal point so integral reals (1.0 -> "1") stay inside the grammar's
		// real production instead of re-parsing as integers.
		if (!text.contains('.')) {
			text += ".0";
		}
		return text;
	} else if constexpr (std::is_same_v<raw_type, std::chrono::nanoseconds>) {
		return format_duration(raw);
	} else if constexpr (std::is_same_v<raw_type, boost::urls::url>) {
		return std::string(raw.buffer());
	} else {
		// std::string: quote and escape so the result re-parses as a string in the grammar.
		std::string quoted = "\"";
		for (const char character : raw) {
			if (character == '"' || character == '\\') {
				quoted += '\\';
			}
			quoted += character;
		}
		quoted += '"';
		return quoted;
	}
}

boost::json::string_view json_key(std::string_view key) { return {key.data(), key.size()}; }

/// JSON form of one scalar alternative (never an array).
template <typename Raw> boost::json::value json_scalar(const Raw &raw) {
	using raw_type = std::decay_t<Raw>;
	boost::json::value result;
	if constexpr (std::is_same_v<raw_type, std::monostate>) {
		return result; // null
	} else if constexpr (std::is_same_v<raw_type, std::chrono::nanoseconds>) {
		const std::string text = format_duration(raw);
		result = boost::json::string_view(text.data(), text.size());
	} else if constexpr (std::is_same_v<raw_type, boost::urls::url>) {
		const std::string text(raw.buffer());
		result = boost::json::string_view(text.data(), text.size());
	} else if constexpr (std::is_same_v<raw_type, std::string>) {
		result = boost::json::string_view(raw.data(), raw.size());
	} else {
		// bool, std::int64_t, double
		result = raw;
	}
	return result;
}

/// Array elements are separated by ',' and the array is closed by ']': a URL element whose
/// text contains one of those (or whitespace or '"') must be quoted to survive re-parsing.
/// The grammar classifies a quoted URL-looking array element back as a URL, so the element
/// keeps its type across a to_string/parse_value round-trip (doc 03).
std::string format_array_element(const config_scalar &element) {
	if (std::holds_alternative<boost::urls::url>(element)) {
		const std::string text(std::get<boost::urls::url>(element).buffer());
		constexpr std::string_view delimiters = ",]\" \t\n\r\f\v";
		if (text.find_first_of(delimiters) != std::string::npos) {
			return format_scalar(text); // quote + escape, like a string
		}
		return to_string(element);
	}
	if (std::holds_alternative<std::string>(element)) {
		const auto &text = std::get<std::string>(element);
		// A string that looks like a URL would re-parse as a URL (quoted-URL rule in the
		// grammar): escape its '/' as "\/" so the raw quoted text contains no "://" and the
		// element stays a string across a round-trip (doc 03).
		if (text.contains("://") && boost::urls::parse_uri(text).has_value()) {
			std::string quoted = format_scalar(text);
			std::size_t position = 0;
			while ((position = quoted.find('/', position)) != std::string::npos) {
				quoted.replace(position, 1, "\\/");
				position += 2;
			}
			return quoted;
		}
	}
	return to_string(element);
}

} // namespace

std::string_view to_string(config_type type) noexcept {
	switch (type) {
	case config_type::none:
		return "none";
	case config_type::boolean:
		return "boolean";
	case config_type::integer:
		return "integer";
	case config_type::real:
		return "real";
	case config_type::duration:
		return "duration";
	case config_type::url:
		return "url";
	case config_type::string:
		return "string";
	case config_type::array:
		return "array";
	}
	std::unreachable();
}

std::string to_string(const config_scalar &value) {
	return std::visit([](const auto &raw) { return format_scalar(raw); }, value);
}

std::string to_string(const config_value &value) {
	return std::visit(
	    [](const auto &raw) -> std::string {
		    if constexpr (std::is_same_v<std::decay_t<decltype(raw)>, config_array>) {
			    std::string out = "[";
			    bool first = true;
			    for (const config_scalar &element : raw) {
				    if (!first) {
					    out += ", ";
				    }
				    first = false;
				    out += format_array_element(element);
			    }
			    out += ']';
			    return out;
		    } else {
			    return format_scalar(raw);
		    }
	    },
	    value);
}

boost::json::value to_json(const config_value &value) {
	// holds_alternative + std::get (references, no raw pointers — AGENTS.md). A std::visit
	// lambda returning boost::json::value would also trigger the -Wstringop-overflow false
	// positive in boost::json::storage_ptr under GCC + ASan (see CMakeLists).
	if (std::holds_alternative<bool>(value)) {
		return json_scalar(std::get<bool>(value));
	}
	if (std::holds_alternative<std::int64_t>(value)) {
		return json_scalar(std::get<std::int64_t>(value));
	}
	if (std::holds_alternative<double>(value)) {
		return json_scalar(std::get<double>(value));
	}
	if (std::holds_alternative<std::chrono::nanoseconds>(value)) {
		return json_scalar(std::get<std::chrono::nanoseconds>(value));
	}
	if (std::holds_alternative<boost::urls::url>(value)) {
		return json_scalar(std::get<boost::urls::url>(value));
	}
	if (std::holds_alternative<std::string>(value)) {
		return json_scalar(std::get<std::string>(value));
	}
	if (std::holds_alternative<config_array>(value)) {
		boost::json::array elements;
		for (const config_scalar &element : std::get<config_array>(value)) {
			elements.push_back(
			    std::visit([](const auto &raw) { return json_scalar(raw); }, element));
		}
		boost::json::value result;
		result = std::move(elements);
		return result;
	}
	return boost::json::value{}; // monostate -> null
}

boost::json::value to_json(const config_ref &ref) {
	boost::json::object result;
	for (const field_view &field : ref.fields) {
		result.emplace(json_key(field.name), to_json(field.get()));
	}
	return result;
}

} // namespace datadog
