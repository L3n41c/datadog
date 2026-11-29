// src/core/config_grammar.cpp
// Boost.Spirit X3 grammar for the two-level configuration file (doc 03): sections, `key: value`
// parameters, typed values and comments — plus the single-value parser reused by IPC `set`.
// Errors are reported with a 1-based line and column.
//
// The parse runs over a std::string copy so that all iterators are proper class iterators, not
// raw char pointers (the project forbids raw pointers, AGENTS.md).

#include <datadog/config.hpp>
#include <datadog/config_grammar.hpp>

#include <boost/fusion/container/vector/vector.hpp>
#include <boost/fusion/sequence/intrinsic/at.hpp>
#include <boost/spirit/home/x3/auxiliary/attr.hpp>
#include <boost/spirit/home/x3/auxiliary/eol.hpp>
#include <boost/spirit/home/x3/auxiliary/guard.hpp>
#include <boost/spirit/home/x3/char/char.hpp>
#include <boost/spirit/home/x3/char/char_class.hpp>
#include <boost/spirit/home/x3/core/parse.hpp>
#include <boost/spirit/home/x3/core/parser.hpp>
#include <boost/spirit/home/x3/core/skip_over.hpp>
#include <boost/spirit/home/x3/nonterminal/rule.hpp>
#include <boost/spirit/home/x3/operator/alternative.hpp>
#include <boost/spirit/home/x3/operator/difference.hpp>
#include <boost/spirit/home/x3/operator/kleene.hpp>
#include <boost/spirit/home/x3/operator/sequence.hpp>
#include <boost/spirit/home/x3/support/expectation.hpp>
#include <boost/spirit/home/x3/support/unused.hpp>
#include <boost/url/parse.hpp>
#include <boost/url/url.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace datadog::grammar {
namespace {

namespace x3 = boost::spirit::x3;
namespace ascii = boost::spirit::x3::ascii;

using iterator = std::string::const_iterator;

// Internal AST: each node also carries the iterator where it starts, so that semantic errors
// (duplicate keys, duplicate sections/names) can report an exact line/column.
using parsed_param = boost::fusion::vector<std::string, config_value, iterator>;
using parsed_section = boost::fusion::vector<std::string, std::vector<parsed_param>, iterator>;

/// 1-based line/column of `where` in `text`.
[[nodiscard]] config_error make_error(const std::string &text, iterator where,
                                      std::string message) {
	std::size_t line = 1;
	std::size_t column = 1;
	for (iterator current = text.begin(); current != where && current != text.end(); ++current) {
		if (*current == '\n') {
			++line;
			column = 1;
		} else {
			++column;
		}
	}
	return config_error{.line = line, .column = column, .message = std::move(message)};
}

bool is_identifier_start(char character) {
	return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
	       character == '_';
}

bool is_identifier_char(char character) {
	return is_identifier_start(character) || (character >= '0' && character <= '9');
}

bool is_space(char character) {
	return character == ' ' || character == '\t' || character == '\n' || character == '\r' ||
	       character == '\f' || character == '\v';
}

bool is_digit(char character) { return character >= '0' && character <= '9'; }

/// Rules rethrow expectation failures; the parse entry points catch them at the top level and
/// turn them into config_error with line/column.
struct rethrow_error {
	template <typename It, typename Exception, typename Ctx>
	x3::error_handler_result on_error([[maybe_unused]] It &first, [[maybe_unused]] It const &last,
	                                  [[maybe_unused]] Exception const &exception,
	                                  [[maybe_unused]] Ctx const &ctx) const {
		return x3::error_handler_result::rethrow;
	}
};

/// identifier = [a-zA-Z_] [a-zA-Z0-9_]* (plugin names and parameter keys are ASCII).
struct identifier_parser : x3::parser<identifier_parser> {
	template <typename It, typename Ctx>
	bool parse(It &first, It const &last, Ctx const &ctx, [[maybe_unused]] x3::unused_type unused,
	           std::string &attr) const {
		x3::skip_over(first, last, ctx);
		if (first == last || !is_identifier_start(*first)) {
			return false;
		}
		const It start = first;
		++first;
		while (first != last && is_identifier_char(*first)) {
			++first;
		}
		attr = std::string(start, first);
		return true;
	}
};

// --- Typed scalar classification (doc 03): boolean, duration, integer, real, URL, string ---

/// nullopt = the token does not have this shape; an error = shaped but not representable.
using shaped_scalar = std::optional<std::expected<config_scalar, std::string>>;

[[nodiscard]] bool all_digits(std::string_view text) {
	return !text.empty() &&
	       std::ranges::all_of(text, [](char character) { return is_digit(character); });
}

[[nodiscard]] shaped_scalar match_integer(std::string_view token) {
	const std::size_t digits_begin = token.starts_with('-') ? 1 : 0;
	if (!all_digits(token.substr(digits_begin))) {
		return std::nullopt;
	}
	try {
		return config_scalar{std::stoll(std::string(token))};
	} catch (const std::out_of_range &) {
		return std::unexpected("integer out of range");
	}
}

[[nodiscard]] shaped_scalar match_real(std::string_view token) {
	const std::size_t digits_begin = token.starts_with('-') ? 1 : 0;
	const std::size_t dot = token.find('.', digits_begin);
	if (dot == std::string_view::npos || dot == digits_begin ||
	    !all_digits(token.substr(digits_begin, dot - digits_begin))) {
		return std::nullopt;
	}
	const bool fraction_ok = std::ranges::all_of(
	    token.substr(dot + 1), [](char character) { return is_digit(character); });
	if (!fraction_ok) {
		return std::nullopt;
	}
	// std::stod throws out_of_range on ERANGE, which strtod also sets for UNDERFLOW: a
	// representable subnormal (e.g. to_string(denorm_min)) would be wrongly rejected. strtod
	// returns the subnormal itself and only ±HUGE_VAL on real overflow, so distinguish with
	// isinf. (strtod uses the C locale decimal point; the daemon never calls setlocale.)
	const std::string text_copy(token);
	errno = 0;
	const double value = std::strtod(text_copy.c_str(), nullptr);
	if (errno == ERANGE && std::isinf(value)) {
		return std::unexpected("real out of range");
	}
	return config_scalar{value};
}

constexpr std::int64_t kNanosecondsPerMicrosecond = 1'000;
constexpr std::int64_t kNanosecondsPerMillisecond = 1'000'000;
constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000;
constexpr std::int64_t kNanosecondsPerMinute = 60 * kNanosecondsPerSecond;
constexpr std::int64_t kNanosecondsPerHour = 60 * kNanosecondsPerMinute;

[[nodiscard]] shaped_scalar match_duration(std::string_view token) {
	const std::size_t digits_begin = token.starts_with('-') ? 1 : 0;
	std::size_t digits_end = digits_begin;
	while (digits_end < token.size() && is_digit(token.at(digits_end))) {
		++digits_end;
	}
	if (digits_end == digits_begin) {
		return std::nullopt;
	}
	const std::string_view unit = token.substr(digits_end);
	std::int64_t factor = 0;
	if (unit == "ns") {
		factor = 1;
	} else if (unit == "us") {
		factor = kNanosecondsPerMicrosecond;
	} else if (unit == "ms") {
		factor = kNanosecondsPerMillisecond;
	} else if (unit == "s") {
		factor = kNanosecondsPerSecond;
	} else if (unit == "m") {
		factor = kNanosecondsPerMinute;
	} else if (unit == "h") {
		factor = kNanosecondsPerHour;
	} else {
		return std::nullopt;
	}
	try {
		const std::int64_t count = std::stoll(std::string(token.substr(0, digits_end)));
		// Unsigned magnitude: safe even for INT64_MIN, whose negation would overflow. The bound
		// is sign-aware: a negative count may use the full 2^63 magnitude (|INT64_MIN|), so
		// nanoseconds::min() itself (-9223372036854775808ns) is accepted (doc 03 round-trip).
		const auto magnitude =
		    count < 0 ? 0U - static_cast<std::uint64_t>(count) : static_cast<std::uint64_t>(count);
		const auto limit =
		    (count < 0 ? static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1U
		               : static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) /
		    static_cast<std::uint64_t>(factor);
		if (magnitude > limit) {
			return std::unexpected("duration out of range");
		}
		return config_scalar{std::chrono::nanoseconds{count * factor}};
	} catch (const std::out_of_range &) {
		return std::unexpected("duration out of range");
	}
}

/// Classifies a bare token: boolean, then duration, then integer, then real, then URL (if it
/// contains "://" and boost::urls::parse_uri accepts it), otherwise a plain string (doc 03).
[[nodiscard]] std::expected<config_scalar, std::string> classify_token(std::string_view token) {
	if (token == "true") {
		return config_scalar{true};
	}
	if (token == "false") {
		return config_scalar{false};
	}
	if (auto matched = match_duration(token)) {
		return *matched;
	}
	if (auto matched = match_integer(token)) {
		return *matched;
	}
	if (auto matched = match_real(token)) {
		return *matched;
	}
	if (token.contains("://")) {
		if (auto parsed = boost::urls::parse_uri(token); parsed.has_value()) {
			return config_scalar{boost::urls::url{parsed.value()}};
		}
	}
	return config_scalar{std::string(token)};
}

/// value = array | scalar; scalar = quoted string | bare token (doc 03). A leading '[' or '"'
/// commits: malformed arrays/strings are errors, not bare strings.
struct typed_value_parser : x3::parser<typed_value_parser> {
	template <typename It, typename Ctx>
	bool parse(It &first, It const &last, Ctx const &ctx, [[maybe_unused]] x3::unused_type unused,
	           config_value &attr) const {
		x3::skip_over(first, last, ctx);
		if (first == last) {
			return false;
		}
		if (*first == '[') {
			parse_array(first, last, ctx, attr);
			return true;
		}
		config_scalar scalar;
		if (!parse_scalar(first, last, ctx, false, scalar)) {
			return false;
		}
		attr = detail::lift_scalar(scalar);
		return true;
	}

  private:
	/// A bare token ends at whitespace; inside arrays it also ends at ',', '"' and at ']' —
	/// except a ']' that closes a '[' inside the token (e.g. the IPv6 host of
	/// http://[::1]:8080), which is part of the token.
	static bool stops(char character, bool in_array, std::size_t bracket_depth) {
		if (is_space(character)) {
			return true;
		}
		if (!in_array) {
			return false;
		}
		if (character == ',' || character == '"') {
			return true;
		}
		return character == ']' && bracket_depth == 0;
	}

	template <typename It, typename Ctx>
	static void parse_array(It &first, It const &last, Ctx const &ctx, config_value &attr) {
		++first; // consume '['
		config_array elements;
		x3::skip_over(first, last, ctx);
		if (first != last && *first != ']') {
			for (;;) {
				config_scalar element;
				if (!parse_scalar(first, last, ctx, true, element)) {
					throw x3::expectation_failure<It>(first, "array element");
				}
				elements.push_back(std::move(element));
				x3::skip_over(first, last, ctx);
				if (first == last) {
					throw x3::expectation_failure<It>(first, "']'");
				}
				if (*first == ',') {
					++first;
					x3::skip_over(first, last, ctx);
					continue;
				}
				if (*first == ']') {
					break;
				}
				throw x3::expectation_failure<It>(first, "',' or ']'");
			}
		}
		if (first == last || *first != ']') {
			throw x3::expectation_failure<It>(first, "']'");
		}
		++first; // consume ']'
		attr = std::move(elements);
	}

	/// Parses one scalar: a quoted string, or a bare token classified by shape. Inside arrays
	/// the bare token also stops at the array delimiters (see stops()).
	template <typename It, typename Ctx>
	static bool parse_scalar(It &first, It const &last, Ctx const &ctx, bool in_array,
	                         config_scalar &attr) {
		x3::skip_over(first, last, ctx);
		if (first == last) {
			return false;
		}
		if (*first == '"') {
			const It raw_begin = first; // raw span: quotes and escapes still intact
			std::string text = parse_quoted(first, last);
			// In arrays, quoting only protects the delimiters (',' ']' whitespace): a quoted
			// element whose RAW text contains "://" and that parses as a URL keeps the URL type,
			// so to_string() can quote URL elements containing ',' or ']' without losing their
			// type. A string that merely looks like a URL is emitted by to_string with its '/'
			// escaped ("\/"), so its raw text has no "://" and it stays a string (doc 03).
			if (in_array && std::string_view(raw_begin, first).contains("://")) {
				if (auto parsed = boost::urls::parse_uri(text); parsed.has_value()) {
					attr = config_scalar{boost::urls::url{parsed.value()}};
					return true;
				}
			}
			attr = std::move(text);
			return true;
		}
		const It start = first;
		std::size_t bracket_depth = 0;
		while (first != last) {
			const char character = *first;
			if (stops(character, in_array, bracket_depth)) {
				break;
			}
			if (in_array && character == '[') {
				++bracket_depth;
			} else if (in_array && character == ']' && bracket_depth > 0) {
				--bracket_depth;
			}
			++first;
		}
		if (first == start) {
			return false;
		}
		auto classified = classify_token(std::string_view(start, first));
		if (!classified) {
			throw x3::expectation_failure<It>(first, classified.error());
		}
		attr = std::move(*classified);
		return true;
	}

	/// Quoted string with escapes \\, \", \/, \n, \t, \r. Unterminated input is an error.
	template <typename It> static std::string parse_quoted(It &first, It const &last) {
		++first; // consume opening '"'
		std::string out;
		for (;;) {
			if (first == last) {
				throw x3::expectation_failure<It>(first, "unterminated string literal");
			}
			const char character = *first;
			if (character == '"') {
				++first;
				return out;
			}
			if (character == '\\') {
				++first;
				if (first == last) {
					throw x3::expectation_failure<It>(first, "unterminated string literal");
				}
				switch (*first) {
				case 'n':
					out += '\n';
					break;
				case 't':
					out += '\t';
					break;
				case 'r':
					out += '\r';
					break;
				case '\\':
					out += '\\';
					break;
				case '/':
					out += '/';
					break;
				case '"':
					out += '"';
					break;
				default:
					throw x3::expectation_failure<It>(first, "unknown escape sequence");
				}
				++first;
				continue;
			}
			out += character;
			++first;
		}
	}
};

struct identifier_class : rethrow_error {};
struct value_class : rethrow_error {};

/// Records where the param/section starts, for the line/column of semantic errors.
struct param_class : rethrow_error {
	template <typename It, typename Attr, typename Ctx>
	void on_success(It const &first, [[maybe_unused]] It const &last, Attr &attr,
	                [[maybe_unused]] Ctx const &ctx) const {
		boost::fusion::at_c<2>(attr) = first;
	}
};

struct section_class : rethrow_error {
	template <typename It, typename Attr, typename Ctx>
	void on_success(It const &first, [[maybe_unused]] It const &last, Attr &attr,
	                [[maybe_unused]] Ctx const &ctx) const {
		boost::fusion::at_c<2>(attr) = first;
	}
};

struct config_class : rethrow_error {};

constexpr x3::rule<identifier_class, std::string> identifier{"identifier"};
constexpr x3::rule<value_class, config_value> value{"value"};
constexpr x3::rule<param_class, parsed_param> param{"param"};
constexpr x3::rule<section_class, parsed_section> section{"section"};
constexpr x3::rule<config_class, std::vector<parsed_section>> config{"config"};

/// `#` starts a comment only where a token would start: the skipper runs between tokens, while
/// a bare token is matched without skipping, so `#` inside a token (e.g. a URL fragment) is
/// part of the token (doc 03).
constexpr auto skipper = ascii::space | (x3::lit('#') >> *(ascii::char_ - x3::eol));

constexpr identifier_parser identifier_parser_instance{};
constexpr typed_value_parser value_parser_instance{};

constexpr auto identifier_def = identifier_parser_instance;
constexpr auto value_def = value_parser_instance;
constexpr auto param_def = (identifier > (x3::lit(':') > value)) >> x3::attr(iterator{});
constexpr auto section_def = (((x3::lit('[') > identifier) > x3::lit(']')) >> *param) >>
                             x3::attr(iterator{});
constexpr auto config_def = *section;

BOOST_SPIRIT_DEFINE(identifier, value, param, section, config)

/// Runs `parser` over `text` with the file skipper. Expectation failures are caught here and
/// converted to config_error with line/column; unconsumed input is an error at its position.
template <typename Parser, typename Attribute>
[[nodiscard]] std::optional<config_error> parse_with(const std::string &text, const Parser &parser,
                                                     std::string_view expected,
                                                     Attribute &attribute) {
	iterator first = text.begin();
	const iterator last = text.end();
	try {
		const bool matched = x3::phrase_parse(first, last, parser, skipper, attribute);
		if (!matched) {
			return make_error(text, first, std::string(expected));
		}
		if (first != last) {
			return make_error(text, first, "unexpected trailing input");
		}
	} catch (const x3::expectation_failure<iterator> &failure) {
		return make_error(text, failure.where(), "expecting " + failure.which() + " here");
	}
	return std::nullopt;
}

/// Semantic pass over the parsed sections: duplicate keys, at most one `[core]`, unique
/// component names (doc 03/06) — each error carries the position of the offending node.
[[nodiscard]] std::expected<config_tree, config_error>
build_tree(const std::string &text, const std::vector<parsed_section> &sections) {
	config_tree tree;
	std::vector<std::string> component_names;
	std::map<std::string, std::size_t> plugin_occurrences;
	bool have_core = false;
	for (const auto &current : sections) {
		const std::string &plugin = boost::fusion::at_c<0>(current);
		const auto &params = boost::fusion::at_c<1>(current);
		const iterator where = boost::fusion::at_c<2>(current);
		config_params section_params;
		std::optional<std::string> explicit_name;
		std::vector<std::string> keys;
		for (const auto &entry : params) {
			const std::string &key = boost::fusion::at_c<0>(entry);
			const config_value &param_value = boost::fusion::at_c<1>(entry);
			const iterator param_where = boost::fusion::at_c<2>(entry);
			if (std::ranges::find(keys, key) != keys.end()) {
				return std::unexpected(
				    make_error(text, param_where, "duplicate key '" + key + "'"));
			}
			keys.push_back(key);
			if (key == "name") {
				if (!std::holds_alternative<std::string>(param_value)) {
					return std::unexpected(
					    make_error(text, param_where, "key 'name' must be a string"));
				}
				explicit_name = std::get<std::string>(param_value);
				continue; // consumed as the component name, not passed to the plugin config
			}
			section_params.emplace_back(key, param_value);
		}
		if (plugin == "core") {
			if (have_core) {
				return std::unexpected(make_error(text, where, "duplicate [core] section"));
			}
			have_core = true;
			tree.core = std::move(section_params);
			continue;
		}
		// The occurrence index counts EVERY section of the plugin in the file, whether it is
		// explicitly named or not (doc 06: "0-based occurrence of that plugin in the file").
		const auto occurrence_it = plugin_occurrences.try_emplace(plugin, 0).first;
		const std::size_t occurrence = occurrence_it->second;
		++occurrence_it->second;
		std::string component_name;
		if (explicit_name) {
			component_name = std::move(*explicit_name);
		} else {
			component_name = plugin + "#" + std::to_string(occurrence);
		}
		if (std::ranges::find(component_names, component_name) != component_names.end()) {
			return std::unexpected(
			    make_error(text, where, "duplicate component name '" + component_name + "'"));
		}
		component_names.push_back(component_name);
		tree.sections.push_back(config_section{
		    .plugin = plugin,
		    .component_name = std::move(component_name),
		    .params = std::move(section_params),
		});
	}
	return tree;
}

[[nodiscard]] std::expected<config_tree, config_error> parse_file(const std::string &text) {
	std::vector<parsed_section> sections;
	if (auto error = parse_with(text, config, "invalid configuration", sections)) {
		return std::unexpected(std::move(*error));
	}
	return build_tree(text, sections);
}

[[nodiscard]] std::expected<config_value, config_error>
parse_single_value(const std::string &text) {
	config_value result;
	if (auto error = parse_with(text, value, "expected a value", result)) {
		return std::unexpected(std::move(*error));
	}
	return result;
}

} // namespace
} // namespace datadog::grammar

namespace datadog {

std::expected<config_tree, config_error> parse_config(std::string_view text) {
	return grammar::parse_file(std::string(text));
}

std::expected<config_value, config_error> parse_value(std::string_view text) {
	return grammar::parse_single_value(std::string(text));
}

} // namespace datadog
