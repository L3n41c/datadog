// include/datadog/config.hpp
// Typed configuration values, atomic config fields and the Boost.Describe-based reflection
// layer shared by the daemon and all plugins (doc 03).

#pragma once

#include <datadog/api.hpp>
#include <datadog/severity.hpp>

#include <boost/core/demangle.hpp>
#include <boost/describe/bases.hpp>
#include <boost/describe/class.hpp>
#include <boost/describe/enum_from_string.hpp>
#include <boost/describe/enum_to_string.hpp>
#include <boost/describe/members.hpp>
#include <boost/json/value.hpp>
#include <boost/mp11/algorithm.hpp>
#include <boost/url/url.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <ratio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <variant>
#include <vector>

namespace datadog {

/// Logical type of a configuration parameter (doc 03).
enum class config_type : std::uint8_t {
	none,
	boolean,
	integer,
	real,
	duration,
	url,
	string,
	array,
};

/// Name of a config_type ("boolean", "integer", ...), used by the IPC `schema` command (doc 07).
[[nodiscard]] DATADOG_API std::string_view to_string(config_type type) noexcept;

/// A scalar (non-array) configuration value.
using config_scalar = std::variant<std::monostate, bool, std::int64_t, double,
                                   std::chrono::nanoseconds, boost::urls::url, std::string>;

/// Array of scalar config values. Flat by design — arrays cannot nest — which keeps
/// config_value a plain non-recursive std::variant alias (doc 03).
using config_array = std::vector<config_scalar>;

/// A parsed configuration value. Durations normalize to nanoseconds and URLs are validated
/// boost::urls::url objects — never strings to be re-parsed later (AGENTS.md, doc 03).
using config_value =
    std::variant<std::monostate, bool, std::int64_t, double, std::chrono::nanoseconds,
                 boost::urls::url, std::string, config_array>;

/// Ordered key/value parameters of one component section (duplicate-checked by the parser).
using config_params = std::vector<std::pair<std::string, config_value>>;

/// Formats a value back to its textual form, re-parseable by the config grammar (durations
/// keep their largest whole unit, strings are quoted and escaped).
DATADOG_API std::string to_string(const config_value &value);
DATADOG_API std::string to_string(const config_scalar &value);

/// JSON representation of a value (durations and URLs as their textual form).
DATADOG_API boost::json::value to_json(const config_value &value);

namespace detail {

template <typename> inline constexpr bool always_false_v = false;

template <typename T> struct is_duration : std::false_type {};
template <typename Rep, typename Period>
struct is_duration<std::chrono::duration<Rep, Period>> : std::true_type {};

template <typename T> struct is_std_vector : std::false_type {};
template <typename... Args> struct is_std_vector<std::vector<Args...>> : std::true_type {};

/// Demangled type name, used as config_ref::struct_name / config_schema::struct_name.
template <typename T> [[nodiscard]] std::string_view type_name() {
	static const std::string name = boost::core::demangle(typeid(T).name());
	return name;
}

/// Lifts a config_scalar into a config_value (the scalar alternatives are shared).
[[nodiscard]] inline config_value lift_scalar(const config_scalar &scalar) {
	return std::visit([](const auto &raw) -> config_value { return raw; }, scalar);
}

/// Logical config_type of a config field value type (the value_type of a config_atomic).
template <typename U> [[nodiscard]] consteval config_type config_type_of() {
	if constexpr (std::is_same_v<U, bool>) {
		return config_type::boolean;
	} else if constexpr (std::is_enum_v<U> || std::is_same_v<U, std::string>) {
		return config_type::string;
	} else if constexpr (std::is_integral_v<U>) {
		return config_type::integer;
	} else if constexpr (std::is_floating_point_v<U>) {
		return config_type::real;
	} else if constexpr (is_duration<U>::value) {
		return config_type::duration;
	} else if constexpr (std::is_same_v<U, boost::urls::url>) {
		return config_type::url;
	} else if constexpr (is_std_vector<U>::value) {
		return config_type::array;
	} else {
		static_assert(always_false_v<U>, "unsupported config field type");
	}
}

} // namespace detail

/// Atomic configuration field (doc 03). Trivially copyable fields are a plain std::atomic<T>
/// accessed relaxed in the hot path; other fields are a std::atomic<std::shared_ptr<const T>>
/// published with release/acquire so a reader that dereferences the pointee is ordered after
/// its construction. Reading a parameter in the hot path is one atomic load, and a hot update
/// is one atomic store — no lock, no whole-struct swap.
template <typename T, bool Trivial = std::is_trivially_copyable_v<T>> class config_atomic;

/// Scalar field: the atomic value is the whole payload, relaxed access suffices.
template <typename T> class config_atomic<T, true> {
  public:
	using value_type = T;

	config_atomic() noexcept = default;
	explicit config_atomic(T value) noexcept : value_(value) {}
	~config_atomic() = default;

	config_atomic(const config_atomic &) = delete;
	config_atomic &operator=(const config_atomic &) = delete;
	config_atomic(config_atomic &&other) noexcept : value_(other.value_.load()) {}
	config_atomic &operator=(config_atomic &&other) noexcept {
		value_.store(other.value_.load());
		return *this;
	}

	[[nodiscard]] T load(std::memory_order order = std::memory_order_seq_cst) const noexcept {
		return value_.load(order);
	}
	void store(T value, std::memory_order order = std::memory_order_seq_cst) noexcept {
		value_.store(value, order);
	}
	/// Hot-path read: a single relaxed atomic load.
	[[nodiscard]] T load_value() const noexcept { return value_.load(std::memory_order_relaxed); }
	/// Hot-path write: a single relaxed atomic store.
	void store_value(T value) noexcept { value_.store(value, std::memory_order_relaxed); }

  private:
	std::atomic<T> value_{};
};

/// Non-scalar field (string, URL, array...): the atomic holds a shared_ptr published with
/// release and read with acquire, so the new pointee is safely visible to every reader.
template <typename T> class config_atomic<T, false> {
  public:
	using value_type = T;

	config_atomic() : value_(std::make_shared<const T>()) {}
	explicit config_atomic(T value) : value_(std::make_shared<const T>(std::move(value))) {}
	~config_atomic() = default;

	config_atomic(const config_atomic &) = delete;
	config_atomic &operator=(const config_atomic &) = delete;
	config_atomic(config_atomic &&other) noexcept : value_(other.value_.load()) {}
	config_atomic &operator=(config_atomic &&other) noexcept {
		value_.store(other.value_.load());
		return *this;
	}

	[[nodiscard]] std::shared_ptr<const T>
	load(std::memory_order order = std::memory_order_seq_cst) const noexcept {
		return value_.load(order);
	}
	void store(std::shared_ptr<const T> value,
	           std::memory_order order = std::memory_order_seq_cst) noexcept {
		value_.store(std::move(value), order);
	}
	/// Hot-path read: one acquire load; the pointee is safely published.
	[[nodiscard]] std::shared_ptr<const T> load_value() const noexcept {
		return value_.load(std::memory_order_acquire);
	}
	/// Hot-path write: one release store publishing the new value.
	void store_value(T value) {
		value_.store(std::make_shared<const T>(std::move(value)), std::memory_order_release);
	}

  private:
	std::atomic<std::shared_ptr<const T>> value_;
};

/// Base of every component configuration: the parameters common to all components (doc 03).
struct common_config {
	/// Per-component log level, hot-changeable at runtime (doc 04).
	config_atomic<severity> log_level{severity::info};
};

// Described in the same namespace as the struct so that ADL finds the descriptor functions.
BOOST_DESCRIBE_STRUCT(common_config, (), (log_level))

/// Converts a scalar field value to its config_scalar representation (enum -> name string,
/// duration -> nanoseconds, URL kept as a url object).
template <typename U> [[nodiscard]] config_scalar to_scalar_value(const U &value) {
	if constexpr (std::is_same_v<U, bool> || std::is_same_v<U, boost::urls::url> ||
	              std::is_same_v<U, std::string>) {
		return value;
	} else if constexpr (std::is_enum_v<U>) {
		return std::string(boost::describe::enum_to_string(value, "?"));
	} else if constexpr (std::is_integral_v<U>) {
		if constexpr (std::is_signed_v<U>) {
			// Unary + promotes small signed types (char...) to int first, keeping the value.
			return static_cast<std::int64_t>(+value);
		} else {
			// Config integers are std::int64_t (doc 03 grammar); an unsigned value above
			// INT64_MAX is not representable — fail loudly instead of wrapping to negative.
			const auto wide = static_cast<std::uint64_t>(value);
			if (wide > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
				throw std::out_of_range("unsigned config value does not fit in std::int64_t");
			}
			return static_cast<std::int64_t>(wide);
		}
	} else if constexpr (std::is_floating_point_v<U>) {
		return static_cast<double>(value);
	} else if constexpr (detail::is_duration<U>::value) {
		// Durations normalize to nanoseconds (int64 count); range-check before casting to
		// avoid signed overflow on extreme values (e.g. seconds::max()). The upper-bound cast
		// is always safe (positive value); the lower-bound cast only for signed reps — for an
		// unsigned rep, casting nanoseconds::min() would wrap, so reject negatives directly.
		if (value > std::chrono::duration_cast<U>(std::chrono::nanoseconds::max())) {
			throw std::out_of_range("duration does not fit in std::chrono::nanoseconds");
		}
		if constexpr (std::is_signed_v<typename U::rep>) {
			if (value < std::chrono::duration_cast<U>(std::chrono::nanoseconds::min())) {
				throw std::out_of_range("duration does not fit in std::chrono::nanoseconds");
			}
		} else if (value < U::zero()) {
			throw std::out_of_range("duration does not fit in std::chrono::nanoseconds");
		}
		return std::chrono::duration_cast<std::chrono::nanoseconds>(value);
	} else {
		static_assert(detail::always_false_v<U>, "unsupported config field type");
	}
}

/// Converts a field value to its config_value representation (vector fields become arrays).
template <typename U> [[nodiscard]] config_value to_config_value(const U &value) {
	if constexpr (detail::is_std_vector<U>::value) {
		config_array result;
		result.reserve(value.size());
		for (const auto &element : value) {
			result.push_back(to_scalar_value(element));
		}
		return result;
	} else {
		return detail::lift_scalar(to_scalar_value(value));
	}
}

/// shared_ptr-backed atomic fields load a std::shared_ptr<const U>; dereference it.
template <typename U>
[[nodiscard]] config_value to_config_value(const std::shared_ptr<const U> &value) {
	return to_config_value(*value);
}

/// Converts a config_value (or config_scalar) to a field value type, with
/// range/representability checks. A mismatch is an error string, never an exception (doc 03).
template <typename U, typename Variant>
[[nodiscard]] std::expected<U, std::string> convert(const Variant &value);

namespace detail {

// Variant access uses holds_alternative + std::get (references), never raw pointers
// (AGENTS.md forbids raw pointers).

template <typename U, typename Variant>
[[nodiscard]] std::expected<U, std::string> convert_enum(const Variant &value) {
	if (std::holds_alternative<std::string>(value)) {
		const auto &name = std::get<std::string>(value);
		U parsed{};
		if (boost::describe::enum_from_string(name, parsed)) {
			return parsed;
		}
		return std::unexpected("unknown enumerator '" + name + "'");
	}
	return std::unexpected("expected a string (enumeration name)");
}

template <typename U, typename Variant>
[[nodiscard]] std::expected<U, std::string> convert_integer(const Variant &value) {
	if (!std::holds_alternative<std::int64_t>(value)) {
		return std::unexpected("expected an integer");
	}
	const auto &raw = std::get<std::int64_t>(value);
	if constexpr (std::is_unsigned_v<U>) {
		// Representability does not depend on sizeof: a negative value never fits an
		// unsigned target, even a full-width one.
		if (raw < 0) {
			return std::unexpected("integer out of range");
		}
		if constexpr (sizeof(U) < sizeof(std::uint64_t)) {
			if (raw > static_cast<std::int64_t>(+std::numeric_limits<U>::max())) {
				return std::unexpected("integer out of range");
			}
		}
	} else if constexpr (sizeof(U) < sizeof(std::int64_t)) {
		// Unary + promotes small signed types (char...) to int before the widening cast.
		const auto lowest = static_cast<std::int64_t>(+std::numeric_limits<U>::lowest());
		const auto highest = static_cast<std::int64_t>(+std::numeric_limits<U>::max());
		if (raw < lowest || raw > highest) {
			return std::unexpected("integer out of range");
		}
	}
	return static_cast<U>(raw);
}

template <typename U, typename Variant>
[[nodiscard]] std::expected<U, std::string> convert_real(const Variant &value) {
	if (std::holds_alternative<double>(value)) {
		const auto &raw = std::get<double>(value);
		if constexpr (sizeof(U) < sizeof(double)) {
			// Reject values that would narrow to infinity (e.g. 1e100 into float).
			const auto limit = static_cast<double>(std::numeric_limits<U>::max());
			if (raw > limit || raw < -limit) {
				return std::unexpected("real out of range");
			}
		}
		return static_cast<U>(raw);
	}
	if (std::holds_alternative<std::int64_t>(value)) {
		// std::int64_t always fits in every floating-point U (even float: 9.2e18 < 3.4e38).
		return static_cast<U>(std::get<std::int64_t>(value));
	}
	return std::unexpected("expected a real number");
}

template <typename U, typename Variant>
[[nodiscard]] std::expected<U, std::string> convert_duration(const Variant &value) {
	if (!std::holds_alternative<std::chrono::nanoseconds>(value)) {
		return std::unexpected("expected a duration (e.g. 20s)");
	}
	const auto &raw = std::get<std::chrono::nanoseconds>(value);
	if constexpr (std::is_unsigned_v<typename U::rep>) {
		// A negative duration would wrap around when cast to an unsigned rep.
		if (raw < std::chrono::nanoseconds::zero()) {
			return std::unexpected("duration out of range");
		}
	}
	if constexpr (std::ratio_less_v<typename U::period, std::nano>) {
		// U is finer than nanoseconds: duration_cast<U>(raw) scales up and could overflow.
		// Bound raw by U::max() expressed in nanoseconds (a safe division).
		if (raw > std::chrono::duration_cast<std::chrono::nanoseconds>(U::max())) {
			return std::unexpected("duration out of range");
		}
	}
	const U truncated = std::chrono::duration_cast<U>(raw);
	if (std::chrono::duration_cast<std::chrono::nanoseconds>(truncated) == raw) {
		return truncated;
	}
	return std::unexpected("duration is not a whole number of the target unit");
}

template <typename U, typename Variant>
[[nodiscard]] std::expected<U, std::string> convert_array(const Variant &value) {
	using element_type = U::value_type;
	if (!std::holds_alternative<config_array>(value)) {
		return std::unexpected("expected an array");
	}
	const auto &raw = std::get<config_array>(value);
	U result;
	result.reserve(raw.size());
	for (const config_scalar &element : raw) {
		auto converted = convert<element_type>(element);
		if (!converted) {
			return std::unexpected(converted.error());
		}
		result.push_back(std::move(*converted));
	}
	return result;
}

} // namespace detail

template <typename U, typename Variant>
[[nodiscard]] std::expected<U, std::string> convert(const Variant &value) {
	if constexpr (std::is_same_v<U, bool>) {
		if (std::holds_alternative<bool>(value)) {
			return std::get<bool>(value);
		}
		return std::unexpected("expected a boolean");
	} else if constexpr (std::is_enum_v<U>) {
		return detail::convert_enum<U>(value);
	} else if constexpr (std::is_integral_v<U>) {
		return detail::convert_integer<U>(value);
	} else if constexpr (std::is_floating_point_v<U>) {
		return detail::convert_real<U>(value);
	} else if constexpr (detail::is_duration<U>::value) {
		return detail::convert_duration<U>(value);
	} else if constexpr (std::is_same_v<U, boost::urls::url>) {
		if (std::holds_alternative<boost::urls::url>(value)) {
			return std::get<boost::urls::url>(value);
		}
		return std::unexpected("expected a URL");
	} else if constexpr (std::is_same_v<U, std::string>) {
		if (std::holds_alternative<std::string>(value)) {
			return std::get<std::string>(value);
		}
		return std::unexpected("expected a string");
	} else if constexpr (detail::is_std_vector<U>::value) {
		return detail::convert_array<U>(value);
	} else {
		static_assert(detail::always_false_v<U>, "unsupported config field type");
	}
}

// Field/struct names are OWNED strings, not string_views: they originate from Boost.Describe
// statics compiled inside the plugin .so, so a string_view would dangle once the plugin is
// dlclose'd (e.g. a config_schema returned by the IPC `schema` command after the last component
// of the plugin was destroyed). Owning the names makes config_schema self-contained (doc 02).

/// Type-erased view of one config field. The get/set closures are bound to the configuration
/// instance at make_config_ref() time, so no raw pointer crosses the plugin boundary (doc 03).
struct field_view {
	std::string name;
	config_type type;
	std::function<config_value()> get;
	/// Conversion-only check: same conversion as set() but no store, so a multi-field update
	/// can be validated in full before any live field is modified (doc 06 atomicity).
	std::function<std::expected<void, std::string>(const config_value &)> validate;
	std::function<std::expected<void, std::string>(const config_value &)> set;
};

/// Type-erased access to a live component configuration — what component::config() returns.
/// Valid only while the component (and its configuration) is alive. Base-class fields come
/// first (common_config::log_level included).
struct config_ref {
	std::string struct_name;
	std::vector<field_view> fields;
};

/// Static description of one config field: name, type and default value.
struct field_schema {
	std::string name;
	config_type type;
	config_value default_value;
	std::string description;
};

/// Static description of a config struct, as returned by a plugin's describe_config callback.
struct config_schema {
	std::string struct_name;
	std::vector<field_schema> fields;
};

/// JSON dump of a live configuration: {field: value} (used by `datadogctl dump`, doc 03).
DATADOG_API boost::json::value to_json(const config_ref &ref);

namespace detail {

template <typename T> void append_fields(config_ref &ref, T &cfg) {
	boost::mp11::mp_for_each<boost::describe::describe_bases<T, boost::describe::mod_any_access>>(
	    [&ref, &cfg](auto base_descriptor) {
		    using base_type = decltype(base_descriptor)::type;
		    append_fields(ref, static_cast<base_type &>(cfg));
	    });
	boost::mp11::mp_for_each<boost::describe::describe_members<T, boost::describe::mod_any_access>>(
	    [&ref, &cfg](auto member_descriptor) {
		    using member_type = std::remove_cvref_t<decltype(cfg.*member_descriptor.pointer)>;
		    using value_type = member_type::value_type;
		    field_view view{};
		    view.name = member_descriptor.name;
		    view.type = config_type_of<value_type>();
		    view.get = [&cfg, pointer = member_descriptor.pointer] -> config_value {
			    return to_config_value((cfg.*pointer).load_value());
		    };
		    // No capture needed: value_type is a type, and validate never touches the member.
		    view.validate = [](const config_value &value) -> std::expected<void, std::string> {
			    auto converted = convert<value_type>(value);
			    if (!converted) {
				    return std::unexpected(converted.error());
			    }
			    return {};
		    };
		    view.set = [&cfg, pointer = member_descriptor.pointer](
		                   const config_value &value) -> std::expected<void, std::string> {
			    auto converted = convert<value_type>(value);
			    if (!converted) {
				    return std::unexpected(converted.error());
			    }
			    (cfg.*pointer).store_value(std::move(*converted));
			    return {};
		    };
		    ref.fields.push_back(std::move(view));
	    });
}

template <typename T> void append_schema_fields(config_schema &schema, const T &defaults) {
	boost::mp11::mp_for_each<boost::describe::describe_bases<T, boost::describe::mod_any_access>>(
	    [&schema, &defaults](auto base_descriptor) {
		    using base_type = decltype(base_descriptor)::type;
		    append_schema_fields(schema, static_cast<const base_type &>(defaults));
	    });
	boost::mp11::mp_for_each<boost::describe::describe_members<T, boost::describe::mod_any_access>>(
	    [&schema, &defaults](auto member_descriptor) {
		    using member_type = std::remove_cvref_t<decltype(defaults.*member_descriptor.pointer)>;
		    using value_type = member_type::value_type;
		    field_schema field{};
		    field.name = member_descriptor.name;
		    field.type = config_type_of<value_type>();
		    field.default_value =
		        to_config_value((defaults.*member_descriptor.pointer).load_value());
		    field.description = "";
		    schema.fields.push_back(std::move(field));
	    });
}

} // namespace detail

/// Builds the type-erased view of a live configuration from BOOST_DESCRIBE_STRUCT(T, ...),
/// binding cfg into the get/set closures (doc 03).
template <typename T> [[nodiscard]] config_ref make_config_ref(T &cfg) {
	config_ref ref;
	ref.struct_name = detail::type_name<T>();
	detail::append_fields(ref, cfg);
	return ref;
}

/// Builds the static schema of a config struct from a defaults instance (doc 03).
template <typename T> [[nodiscard]] config_schema make_schema(const T &defaults) {
	config_schema schema;
	schema.struct_name = detail::type_name<T>();
	detail::append_schema_fields(schema, defaults);
	return schema;
}

/// Builds a config struct from file/IPC parameters through the same Describe walk as
/// make_config_ref, so validation, instantiation, hot reload and IPC `set` share one code
/// path: unknown key or duplicate key -> error, missing key -> schema default (doc 03).
template <typename T> class config_builder {
  public:
	[[nodiscard]] static std::expected<T, std::string> from_params(const config_params &params,
	                                                               const config_schema &schema) {
		T cfg{};
		config_ref ref = make_config_ref(cfg);
		// Missing keys take the schema defaults (doc 03), which may differ from T{} when the
		// schema was built from a customized defaults instance. schema.fields and ref.fields
		// come from the same Describe walk, so they are in the same order.
		for (std::size_t index = 0; index < schema.fields.size(); ++index) {
			auto applied = ref.fields.at(index).set(schema.fields.at(index).default_value);
			if (!applied) {
				return std::unexpected("default of key '" +
				                       std::string(schema.fields.at(index).name) +
				                       "': " + applied.error());
			}
		}
		std::vector<std::string> seen;
		for (const auto &[key, value] : params) {
			if (std::ranges::find(seen, key) != seen.end()) {
				return std::unexpected("duplicate key '" + key + "'");
			}
			seen.push_back(key);
			const auto schema_it = std::ranges::find_if(
			    schema.fields, [&key](const field_schema &field) { return field.name == key; });
			if (schema_it == schema.fields.end()) {
				return std::unexpected("unknown key '" + key + "'");
			}
			const auto index =
			    static_cast<std::size_t>(std::distance(schema.fields.begin(), schema_it));
			auto result = ref.fields.at(index).set(value);
			if (!result) {
				return std::unexpected("key '" + key + "': " + result.error());
			}
		}
		return cfg;
	}
};

} // namespace datadog
