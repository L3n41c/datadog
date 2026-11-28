// Unit tests for libdatadog_core.so: version, severity (doc 04), config types and reflection
// (doc 03), plugin ABI (doc 02).

#include <datadog/config.hpp>
#include <datadog/core.hpp>
#include <datadog/plugin_api.hpp>
#include <datadog/severity.hpp>
#include <datadog/version.h>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/describe/class.hpp>
#include <boost/json/object.hpp>
#include <boost/url/url.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <ratio>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

// Test config struct with a base class: mirrors what every plugin config looks like (doc 03).
struct test_config : datadog::common_config {
	datadog::config_atomic<bool> flag{true};
	datadog::config_atomic<std::int64_t> count{42};
	datadog::config_atomic<double> ratio{1.5};
	datadog::config_atomic<std::chrono::seconds> interval{std::chrono::seconds{20}};
	datadog::config_atomic<boost::urls::url> endpoint{boost::urls::url{"https://example.org"}};
	datadog::config_atomic<std::string> label{"prod"};
	datadog::config_atomic<std::vector<std::string>> tags;
};

// Described in the same (anonymous) namespace as the struct so that ADL finds the descriptors.
BOOST_DESCRIBE_STRUCT(test_config, (datadog::common_config),
                      (flag, count, ratio, interval, endpoint, label, tags))

constexpr std::int64_t kInitialValue = 7;
constexpr int kMovedValue = 5;

// A uint64 default above INT64_MAX is not representable in config_value (int64 integers).
struct wide_config : datadog::common_config {
	datadog::config_atomic<std::uint64_t> big{std::numeric_limits<std::uint64_t>::max()};
};

BOOST_DESCRIBE_STRUCT(wide_config, (datadog::common_config), (big))

// A duration above the int64 nanoseconds range is not representable either. Separate structs so
// each EXPECT_THROW below actually reaches its own field.
struct huge_duration_config : datadog::common_config {
	datadog::config_atomic<std::chrono::seconds> span{std::chrono::seconds::max()};
};

BOOST_DESCRIBE_STRUCT(huge_duration_config, (datadog::common_config), (span))

struct huge_unsigned_duration_config : datadog::common_config {
	datadog::config_atomic<std::chrono::duration<std::uint64_t, std::nano>> unano{
	    std::chrono::duration<std::uint64_t, std::nano>::max()};
};

BOOST_DESCRIBE_STRUCT(huge_unsigned_duration_config, (datadog::common_config), (unano))
constexpr std::int64_t kUpdatedValue = 9;
constexpr std::int64_t kCountParam = 7;
constexpr std::int64_t kCountSet = 43;
constexpr std::chrono::seconds kFiveSeconds{5};

class mock_component final : public datadog::component {
  public:
	explicit mock_component(std::string name)
	    : name_(std::move(name)), ref_(datadog::make_config_ref(cfg_)) {}

	std::string_view component_name() const noexcept override { return name_; }
	std::string_view plugin_name() const noexcept override { return "mock"; }
	const datadog::config_ref &config() noexcept override { return ref_; }
	auto run() -> boost::asio::awaitable<void> override { co_return; }

  private:
	std::string name_;
	test_config cfg_;
	datadog::config_ref ref_;
};

const datadog::field_view &find_field(const datadog::config_ref &ref, std::string_view name) {
	for (const auto &field : ref.fields) {
		if (field.name == name) {
			return field;
		}
	}
	ADD_FAILURE() << "field not found: " << name;
	return ref.fields.front();
}

} // namespace

TEST(DatadogCoreTest, CoreVersionIsNotEmpty) { EXPECT_FALSE(datadog::core_version().empty()); }

TEST(DatadogCoreTest, CoreVersionMatchesProjectVersion) {
	EXPECT_EQ(datadog::core_version(), datadog::kVERSION);
}

TEST(SeverityTest, RoundTrip) {
	for (const datadog::severity level : {
	         datadog::severity::trace,
	         datadog::severity::debug,
	         datadog::severity::info,
	         datadog::severity::warning,
	         datadog::severity::error,
	         datadog::severity::critical,
	     }) {
		const auto name = datadog::to_string(level);
		EXPECT_EQ(datadog::parse_severity(name), level);
	}
}

TEST(SeverityTest, ParseRejectsUnknown) {
	EXPECT_FALSE(datadog::parse_severity("nope").has_value());
	EXPECT_FALSE(datadog::parse_severity("").has_value());
	EXPECT_FALSE(datadog::parse_severity("INFO").has_value()); // case-sensitive
}

TEST(SeverityTest, StreamOperatorPrintsName) {
	std::ostringstream stream;
	stream << datadog::severity::warning;
	EXPECT_EQ(stream.str(), "warning");
}

TEST(ConfigAtomicTest, ScalarRelaxedAccess) {
	datadog::config_atomic<std::int64_t> field{kInitialValue};
	EXPECT_EQ(field.load_value(), kInitialValue);
	field.store_value(kUpdatedValue);
	EXPECT_EQ(field.load(std::memory_order_relaxed), kUpdatedValue);
}

TEST(ConfigAtomicTest, SharedPtrReleaseAcquire) {
	datadog::config_atomic<std::string> field{std::string("one")};
	EXPECT_EQ(*field.load_value(), "one");
	field.store_value(std::string("two"));
	EXPECT_EQ(*field.load_value(), "two");
}

TEST(ConfigAtomicTest, MovableButNotCopyable) {
	static_assert(!std::is_copy_constructible_v<datadog::config_atomic<int>>);
	static_assert(!std::is_copy_constructible_v<datadog::config_atomic<std::string>>);
	static_assert(std::is_move_constructible_v<datadog::config_atomic<int>>);
	static_assert(std::is_move_constructible_v<datadog::config_atomic<std::string>>);
	datadog::config_atomic<int> source{kMovedValue};
	const datadog::config_atomic<int> destination{std::move(source)};
	EXPECT_EQ(destination.load_value(), kMovedValue);
}

TEST(ConfigValueTest, ToString) {
	using datadog::config_value;
	EXPECT_EQ(datadog::to_string(config_value{true}), "true");
	EXPECT_EQ(datadog::to_string(config_value{false}), "false");
	EXPECT_EQ(datadog::to_string(config_value{std::int64_t{42}}), "42");
	EXPECT_EQ(datadog::to_string(config_value{-7.25}), "-7.25");
	// fixed notation only: the grammar's real production has no exponent
	EXPECT_EQ(datadog::to_string(config_value{1e-7}), "0.0000001");
	// integral reals keep a decimal point so they re-parse as reals, not integers
	EXPECT_EQ(datadog::to_string(config_value{1.0}), "1.0");
	EXPECT_EQ(datadog::to_string(config_value{std::chrono::seconds{20}}), "20s");
	EXPECT_EQ(datadog::to_string(config_value{std::chrono::milliseconds{1500}}), "1500ms");
	EXPECT_EQ(datadog::to_string(config_value{std::chrono::hours{2}}), "2h");
	EXPECT_EQ(datadog::to_string(config_value{std::chrono::nanoseconds{0}}), "0s");
	EXPECT_EQ(datadog::to_string(config_value{std::chrono::nanoseconds{42}}), "42ns");
	EXPECT_EQ(datadog::to_string(config_value{boost::urls::url{"https://example.org"}}),
	          "https://example.org");
	// URL fragments are preserved verbatim (# inside a bare token is not a comment, doc 03)
	EXPECT_EQ(datadog::to_string(config_value{boost::urls::url{"https://example.org/p#section"}}),
	          "https://example.org/p#section");
	EXPECT_EQ(datadog::to_string(config_value{std::string("prod")}), "\"prod\"");
	EXPECT_EQ(datadog::to_string(config_value{std::string("a\"b")}), "\"a\\\"b\"");
	EXPECT_EQ(datadog::to_string(config_value{datadog::config_array{true, std::int64_t{42}}}),
	          "[true, 42]");
}

TEST(ConfigValueTest, Convert) {
	using datadog::config_value;
	const auto seconds =
	    datadog::convert<std::chrono::seconds>(config_value{std::chrono::seconds{20}});
	ASSERT_TRUE(seconds.has_value());
	EXPECT_EQ(*seconds, std::chrono::seconds{20});
	// 1500ms is not a whole number of seconds
	EXPECT_FALSE(
	    datadog::convert<std::chrono::seconds>(config_value{std::chrono::milliseconds{1500}})
	        .has_value());
	// negative durations never fit an unsigned duration rep
	EXPECT_FALSE((datadog::convert<std::chrono::duration<std::uint64_t, std::nano>>(
	                  config_value{std::chrono::nanoseconds{-1}}))
	                 .has_value());

	const auto level = datadog::convert<datadog::severity>(config_value{std::string("debug")});
	ASSERT_TRUE(level.has_value());
	EXPECT_EQ(*level, datadog::severity::debug);
	EXPECT_FALSE(
	    datadog::convert<datadog::severity>(config_value{std::string("nope")}).has_value());

	EXPECT_FALSE(datadog::convert<std::int64_t>(config_value{true}).has_value());
	EXPECT_FALSE(datadog::convert<bool>(config_value{std::int64_t{1}}).has_value());
	EXPECT_FALSE(datadog::convert<std::string>(config_value{std::int64_t{1}}).has_value());

	const auto url =
	    datadog::convert<boost::urls::url>(config_value{boost::urls::url{"https://example.org"}});
	ASSERT_TRUE(url.has_value());
	EXPECT_EQ(url->buffer(), "https://example.org");

	const auto array = datadog::convert<std::vector<std::string>>(
	    config_value{datadog::config_array{std::string("a"), std::string("b")}});
	ASSERT_TRUE(array.has_value());
	EXPECT_EQ(array->size(), 2U);
	EXPECT_EQ(array->at(0), "a");

	// integer range check
	EXPECT_FALSE(datadog::convert<std::int8_t>(config_value{std::int64_t{1000}}).has_value());
	const auto small = datadog::convert<std::int8_t>(config_value{std::int64_t{100}});
	ASSERT_TRUE(small.has_value());
	EXPECT_EQ(*small, 100);
	// negative values never fit an unsigned target, even a full-width one
	EXPECT_FALSE(datadog::convert<std::uint64_t>(config_value{std::int64_t{-1}}).has_value());
	const auto unsigned_value = datadog::convert<std::uint64_t>(config_value{std::int64_t{42}});
	ASSERT_TRUE(unsigned_value.has_value());
	EXPECT_EQ(*unsigned_value, 42U);

	// reals narrowing to float must stay in range
	EXPECT_FALSE(datadog::convert<float>(config_value{1e100}).has_value());
	const auto float_value = datadog::convert<float>(config_value{1.5});
	ASSERT_TRUE(float_value.has_value());
	EXPECT_EQ(*float_value, 1.5F);
}

TEST(ConfigReflectionTest, WalksBaseClassFirst) {
	test_config cfg{};
	const auto ref = datadog::make_config_ref(cfg);
	ASSERT_EQ(ref.fields.size(), 8U);
	EXPECT_FALSE(ref.struct_name.empty());
	// base-class fields first: common_config::log_level
	EXPECT_EQ(ref.fields.at(0).name, "log_level");
	EXPECT_EQ(ref.fields.at(1).name, "flag");
	EXPECT_EQ(ref.fields.at(2).name, "count");
	EXPECT_EQ(ref.fields.at(3).name, "ratio");
	EXPECT_EQ(ref.fields.at(4).name, "interval");
	EXPECT_EQ(ref.fields.at(5).name, "endpoint");
	EXPECT_EQ(ref.fields.at(6).name, "label");
	EXPECT_EQ(ref.fields.at(7).name, "tags");
	EXPECT_EQ(ref.fields.at(0).type, datadog::config_type::string); // severity as string
	EXPECT_EQ(ref.fields.at(1).type, datadog::config_type::boolean);
	EXPECT_EQ(ref.fields.at(2).type, datadog::config_type::integer);
	EXPECT_EQ(ref.fields.at(3).type, datadog::config_type::real);
	EXPECT_EQ(ref.fields.at(4).type, datadog::config_type::duration);
	EXPECT_EQ(ref.fields.at(5).type, datadog::config_type::url);
	EXPECT_EQ(ref.fields.at(6).type, datadog::config_type::string);
	EXPECT_EQ(ref.fields.at(7).type, datadog::config_type::array);
}

TEST(ConfigReflectionTest, BoundGetSet) {
	test_config cfg{};
	const auto ref = datadog::make_config_ref(cfg);

	EXPECT_EQ(std::get<std::int64_t>(find_field(ref, "count").get()), 42);
	ASSERT_TRUE(
	    find_field(ref, "count").set(datadog::config_value{std::int64_t{kCountSet}}).has_value());
	EXPECT_EQ(cfg.count.load_value(), kCountSet);
	EXPECT_FALSE(find_field(ref, "count").set(datadog::config_value{std::string("x")}).has_value());

	// hot log-level change through the generic set path
	ASSERT_TRUE(
	    find_field(ref, "log_level").set(datadog::config_value{std::string("debug")}).has_value());
	EXPECT_EQ(cfg.log_level.load_value(), datadog::severity::debug);
	EXPECT_FALSE(
	    find_field(ref, "log_level").set(datadog::config_value{std::string("nope")}).has_value());

	// shared_ptr-backed URL field
	EXPECT_EQ(std::get<boost::urls::url>(find_field(ref, "endpoint").get()).buffer(),
	          "https://example.org");
	ASSERT_TRUE(find_field(ref, "endpoint")
	                .set(datadog::config_value{boost::urls::url{"http://localhost:1234"}})
	                .has_value());
	EXPECT_EQ(cfg.endpoint.load_value()->buffer(), "http://localhost:1234");

	// duration field
	ASSERT_TRUE(find_field(ref, "interval").set(datadog::config_value{kFiveSeconds}).has_value());
	EXPECT_EQ(cfg.interval.load_value(), kFiveSeconds);
}

TEST(ConfigReflectionTest, SchemaDefaults) {
	const auto schema = datadog::make_schema(test_config{});
	ASSERT_EQ(schema.fields.size(), 8U);
	EXPECT_EQ(schema.fields.at(0).name, "log_level");
	EXPECT_EQ(std::get<std::string>(schema.fields.at(0).default_value), "info");
	const auto count_it = std::ranges::find_if(
	    schema.fields, [](const datadog::field_schema &field) { return field.name == "count"; });
	ASSERT_NE(count_it, schema.fields.end());
	EXPECT_EQ(count_it->type, datadog::config_type::integer);
	EXPECT_EQ(std::get<std::int64_t>(count_it->default_value), 42);
}

TEST(ConfigBuilderTest, FromParamsAppliesValuesAndKeepsDefaults) {
	const auto schema = datadog::make_schema(test_config{});
	datadog::config_params params;
	params.emplace_back("flag", datadog::config_value{false});
	params.emplace_back("count", datadog::config_value{kCountParam});
	const auto cfg = datadog::config_builder<test_config>::from_params(params, schema);
	ASSERT_TRUE(cfg.has_value());
	EXPECT_FALSE(cfg->flag.load_value());
	EXPECT_EQ(cfg->count.load_value(), kCountParam);
	EXPECT_EQ(cfg->log_level.load_value(), datadog::severity::info); // missing key -> default
}

TEST(ConfigBuilderTest, MissingKeysTakeSchemaDefaults) {
	// A schema built from a customized defaults instance must drive the missing keys.
	test_config defaults{};
	defaults.log_level.store_value(datadog::severity::debug);
	const auto schema = datadog::make_schema(defaults);
	const auto cfg = datadog::config_builder<test_config>::from_params({}, schema);
	ASSERT_TRUE(cfg.has_value());
	EXPECT_EQ(cfg->log_level.load_value(), datadog::severity::debug);
	EXPECT_EQ(cfg->count.load_value(), 42);
}

TEST(ConfigBuilderTest, UnrepresentableUnsignedDefaultFailsLoudly) {
	EXPECT_THROW(static_cast<void>(datadog::make_schema(wide_config{})), std::out_of_range);
}

TEST(ConfigBuilderTest, UnrepresentableDurationDefaultFailsLoudly) {
	EXPECT_THROW(static_cast<void>(datadog::make_schema(huge_duration_config{})),
	             std::out_of_range);
	EXPECT_THROW(static_cast<void>(datadog::make_schema(huge_unsigned_duration_config{})),
	             std::out_of_range);
}

TEST(ConfigBuilderTest, UnknownKeyIsAnError) {
	const auto schema = datadog::make_schema(test_config{});
	datadog::config_params params;
	params.emplace_back("nope", datadog::config_value{true});
	const auto cfg = datadog::config_builder<test_config>::from_params(params, schema);
	ASSERT_FALSE(cfg.has_value());
	EXPECT_NE(cfg.error().find("unknown key"), std::string::npos);
}

TEST(ConfigBuilderTest, DuplicateKeyIsAnError) {
	const auto schema = datadog::make_schema(test_config{});
	datadog::config_params params;
	params.emplace_back("flag", datadog::config_value{true});
	params.emplace_back("flag", datadog::config_value{false});
	const auto cfg = datadog::config_builder<test_config>::from_params(params, schema);
	ASSERT_FALSE(cfg.has_value());
	EXPECT_NE(cfg.error().find("duplicate key"), std::string::npos);
}

TEST(ConfigBuilderTest, TypeMismatchIsAnError) {
	const auto schema = datadog::make_schema(test_config{});
	datadog::config_params params;
	params.emplace_back("count", datadog::config_value{std::string("x")});
	const auto cfg = datadog::config_builder<test_config>::from_params(params, schema);
	ASSERT_FALSE(cfg.has_value());
	EXPECT_NE(cfg.error().find("count"), std::string::npos);
}

TEST(ConfigJsonTest, DumpIsAnObjectOfFields) {
	test_config cfg{};
	const auto json = datadog::to_json(datadog::make_config_ref(cfg));
	ASSERT_TRUE(json.is_object());
	const auto &object = json.get_object();
	EXPECT_TRUE(object.at("flag").is_bool());
	EXPECT_TRUE(object.at("flag").get_bool());
	EXPECT_EQ(object.at("count").get_int64(), 42);
	EXPECT_EQ(object.at("log_level").get_string(), "info");
	EXPECT_EQ(object.at("interval").get_string(), "20s");
	EXPECT_EQ(object.at("endpoint").get_string(), "https://example.org");
	EXPECT_EQ(object.at("label").get_string(), "prod");
}

TEST(PluginApiTest, DescriptorMetadata) {
	const datadog::plugin_descriptor descriptor{
	    .name = "mock",
	    .abi_version = datadog::kPluginAbiVersion,
	    .describe_config = [] { return datadog::make_schema(test_config{}); },
	    .create =
	        [](const datadog::create_params &params) {
		        return std::make_unique<mock_component>(params.component_name);
	        },
	};
	EXPECT_EQ(descriptor.name, "mock");
	EXPECT_EQ(descriptor.abi_version, 1U);
	EXPECT_EQ(descriptor.describe_config().fields.size(), 8U);
}

TEST(PluginApiTest, CreateComponentFromParams) {
	const datadog::plugin_descriptor descriptor{
	    .name = "mock",
	    .abi_version = datadog::kPluginAbiVersion,
	    .describe_config = [] { return datadog::make_schema(test_config{}); },
	    .create =
	        [](const datadog::create_params &params) {
		        return std::make_unique<mock_component>(params.component_name);
	        },
	};
	boost::asio::io_context io_context;
	const datadog::create_params params{
	    .component_name = "mock#0",
	    .params = {},
	    .executor = io_context.get_executor(),
	};
	auto created = descriptor.create(params);
	ASSERT_NE(created, nullptr);
	EXPECT_EQ(created->component_name(), "mock#0");
	EXPECT_EQ(created->plugin_name(), "mock");
	EXPECT_EQ(created->config().fields.size(), 8U);
}
