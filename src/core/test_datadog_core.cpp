// Unit tests for libdatadog_core.so: version, severity (doc 04), config types and reflection
// (doc 03), plugin ABI (doc 02).

#include <datadog/component_manager.hpp>
#include <datadog/config.hpp>
#include <datadog/config_grammar.hpp>
#include <datadog/core.hpp>
#include <datadog/ipc.hpp>
#include <datadog/logging.hpp>
#include <datadog/paths.h>
#include <datadog/plugin_api.hpp>
#include <datadog/plugin_registry.hpp>
#include <datadog/severity.hpp>
#include <datadog/version.h>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/cancellation_signal.hpp>
// co_spawn is declared through the BOOST_ASIO_INITFN_AUTO_RESULT_TYPE macros, so
// misc-include-cleaner cannot map the symbol to this public header.
#include <boost/asio/co_spawn.hpp> // NOLINT(misc-include-cleaner)
#include <boost/asio/io_context.hpp>
#include <boost/asio/local/datagram_protocol.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/describe/class.hpp>
#include <boost/json/object.hpp>
#include <boost/json/value.hpp>
#include <boost/log/sources/record_ostream.hpp>
#include <boost/log/sources/severity_feature.hpp>
#include <boost/system/detail/error_code.hpp>
#include <boost/system/system_error.hpp>
#include <boost/url/url.hpp>
#include <gtest/gtest.h>

#include "detail/dev_log_backend.hpp"
#include "executors.hpp"
#include "testing/ipc_test_client.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ratio>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

// geteuid() for the root skip in
// PluginRegistryTest.UnreadableSearchDirectoryIsALoadErrorNotNotFound; glibc declares it via bits
// headers, hence the local NOLINT (misc-include-cleaner). NOLINTNEXTLINE(misc-include-cleaner)
#include <unistd.h>

// SIGUSR1 for ExecutionModelTest.ControlPlaneDeliversSignalsOnItsStrand: a macro from the public
// C signal header; <csignal> does not map it for misc-include-cleaner on glibc.
// NOLINTNEXTLINE(modernize-deprecated-headers,hicpp-deprecated-headers)
#include <signal.h>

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

// Named values for the grammar tests (magic numbers are not allowed outside macros).
constexpr std::int64_t kAnswer = 42;
constexpr std::int64_t kNegativeSeventeen = -17;
constexpr double kOnePointFive = 1.5;
constexpr std::chrono::nanoseconds kTwentySeconds{20'000'000'000};
constexpr std::chrono::nanoseconds kOneAndHalfSeconds{1'500'000'000};
constexpr std::chrono::nanoseconds kTwoMinutes{120'000'000'000};
constexpr std::chrono::nanoseconds kOneHour{3'600'000'000'000};
constexpr std::chrono::nanoseconds kHundredMicroseconds{100'000};
constexpr std::chrono::nanoseconds kFortyTwoNanoseconds{42};
constexpr std::chrono::nanoseconds kMinusFiveSeconds{-5'000'000'000};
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

// A component whose run() suspends on a long timer and records that it observed the cancellation
// (doc 05: components must handle cancellation at every suspension point). The executor is the
// one handed over at creation, as in production (create_params::executor, doc 02).
class cancellable_component final : public datadog::component {
  public:
	cancellable_component(std::string name, boost::asio::any_io_executor executor)
	    : name_(std::move(name)), executor_(std::move(executor)),
	      ref_(datadog::make_config_ref(cfg_)) {}

	std::string_view component_name() const noexcept override { return name_; }
	std::string_view plugin_name() const noexcept override { return "cancellable"; }
	const datadog::config_ref &config() noexcept override { return ref_; }

	auto run() -> boost::asio::awaitable<void> override {
		boost::asio::steady_timer timer(executor_, std::chrono::hours{1});
		try {
			co_await timer.async_wait();
		} catch (const boost::system::system_error &) {
			cancellation_observed_.store(true);
		}
		co_return;
	}

	[[nodiscard]] bool cancellation_observed() const noexcept {
		return cancellation_observed_.load();
	}

  private:
	std::string name_;
	test_config cfg_;
	boost::asio::any_io_executor executor_;
	std::atomic<bool> cancellation_observed_{false};
	datadog::config_ref ref_;
};

// A component whose run() throws: the completion handler must receive the exception (doc 05).
class throwing_component final : public datadog::component {
  public:
	throwing_component(std::string name, boost::asio::any_io_executor executor)
	    : name_(std::move(name)), executor_(std::move(executor)),
	      ref_(datadog::make_config_ref(cfg_)) {}

	std::string_view component_name() const noexcept override { return name_; }
	std::string_view plugin_name() const noexcept override { return "throwing"; }
	const datadog::config_ref &config() noexcept override { return ref_; }

	auto run() -> boost::asio::awaitable<void> override {
		boost::asio::steady_timer timer(executor_, std::chrono::milliseconds{1});
		co_await timer.async_wait();
		throw std::runtime_error("boom");
	}

  private:
	std::string name_;
	test_config cfg_;
	boost::asio::any_io_executor executor_;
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

const datadog::config_value &param_value(const datadog::config_params &params,
                                         std::string_view key) {
	const auto found =
	    std::ranges::find_if(params, [&key](const auto &entry) { return entry.first == key; });
	if (found == params.end()) {
		ADD_FAILURE() << "param not found: " << key;
		static const datadog::config_value fallback;
		return fallback;
	}
	return found->second;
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
	EXPECT_EQ(descriptor.abi_version, 2U);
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

TEST(ConfigGrammarTest, DocExampleParsesWithTypedValues) {
	const std::string text =
	    "# Daemon-wide settings (reserved section name \"core\").\n"
	    "[core]\n"
	    "log_level: info\n"
	    "log_target: journald        # stderr | journald | file:<path> | syslog:<host>:<port>\n"
	    "threads: 0                  # 0 = auto (hardware concurrency, capped)\n"
	    "socket: /run/datadog/datadog.sock\n"
	    "plugin_path: /usr/lib/datadog/plugins\n"
	    "\n"
	    "[foo]\n"
	    "log_level: info\n"
	    "foo_A: true\n"
	    "foo_B: 42\n"
	    "\n"
	    "[bar]\n"
	    "name: bar-prod              # optional explicit component name\n"
	    "log_level: warning\n"
	    "bar_A: https://example.org\n"
	    "bar_B: 20s\n"
	    "\n"
	    "[bar]\n"
	    "name: bar-dev\n"
	    "log_level: debug\n"
	    "bar_A: http://localhost:1234\n"
	    "bar_B: 1s\n";
	const auto result = datadog::parse_config(text);
	ASSERT_TRUE(result.has_value()) << datadog::to_string(result.error());
	const datadog::config_tree &tree = *result;
	ASSERT_EQ(tree.core.size(), 5U);
	EXPECT_EQ(tree.core.at(0).first, "log_level");
	EXPECT_EQ(std::get<std::string>(tree.core.at(0).second), "info");
	EXPECT_EQ(std::get<std::string>(tree.core.at(1).second), "journald");
	EXPECT_EQ(std::get<std::int64_t>(tree.core.at(2).second), 0);
	EXPECT_EQ(std::get<std::string>(tree.core.at(3).second), "/run/datadog/datadog.sock");
	EXPECT_EQ(std::get<std::string>(tree.core.at(4).second), "/usr/lib/datadog/plugins");
	ASSERT_EQ(tree.sections.size(), 3U);
	EXPECT_EQ(tree.sections.at(0).plugin, "foo");
	EXPECT_EQ(tree.sections.at(0).component_name, "foo#0");
	EXPECT_EQ(std::get<bool>(param_value(tree.sections.at(0).params, "foo_A")), true);
	EXPECT_EQ(std::get<std::int64_t>(param_value(tree.sections.at(0).params, "foo_B")), 42);
	EXPECT_EQ(tree.sections.at(1).component_name, "bar-prod");
	EXPECT_EQ(tree.sections.at(2).component_name, "bar-dev");
	// The reserved `name` parameter is consumed by the parser, not passed to the plugin config.
	const auto name_count = std::ranges::count_if(
	    tree.sections.at(1).params, [](const auto &entry) { return entry.first == "name"; });
	EXPECT_EQ(name_count, 0);
	const auto &endpoint =
	    std::get<boost::urls::url>(param_value(tree.sections.at(1).params, "bar_A"));
	EXPECT_EQ(std::string(endpoint.buffer()), "https://example.org");
	EXPECT_EQ(std::get<std::chrono::nanoseconds>(param_value(tree.sections.at(1).params, "bar_B")),
	          std::chrono::nanoseconds{20'000'000'000});
	EXPECT_EQ(std::get<std::chrono::nanoseconds>(param_value(tree.sections.at(2).params, "bar_B")),
	          std::chrono::nanoseconds{1'000'000'000});
}

TEST(ConfigGrammarTest, AutoComponentNamesArePluginHashIndex) {
	const auto result = datadog::parse_config("[bar]\na: 1\n[bar]\nb: 2\n[foo]\nc: 3\n");
	ASSERT_TRUE(result.has_value()) << datadog::to_string(result.error());
	ASSERT_EQ(result->sections.size(), 3U);
	EXPECT_EQ(result->sections.at(0).component_name, "bar#0");
	EXPECT_EQ(result->sections.at(1).component_name, "bar#1");
	EXPECT_EQ(result->sections.at(2).component_name, "foo#0");
}

TEST(ConfigGrammarTest, EmptyFileIsAnEmptyTree) {
	const auto empty = datadog::parse_config("");
	ASSERT_TRUE(empty.has_value());
	EXPECT_TRUE(empty->core.empty());
	EXPECT_TRUE(empty->sections.empty());
	const auto comments_only = datadog::parse_config("# nothing\n# here\n");
	ASSERT_TRUE(comments_only.has_value());
	EXPECT_TRUE(comments_only->sections.empty());
}

TEST(ConfigGrammarTest, ScalarValuesAreTyped) {
	const auto check = [](std::string_view text, const datadog::config_value &expected) {
		const auto parsed = datadog::parse_value(text);
		ASSERT_TRUE(parsed.has_value()) << text << ": " << datadog::to_string(parsed.error());
		EXPECT_EQ(*parsed, expected) << text;
	};
	check("true", datadog::config_value{true});
	check("false", datadog::config_value{false});
	check("42", datadog::config_value{kAnswer});
	check("-17", datadog::config_value{kNegativeSeventeen});
	check("1.5", datadog::config_value{kOnePointFive});
	check("1.", datadog::config_value{1.0});
	check("20s", datadog::config_value{kTwentySeconds});
	check("1500ms", datadog::config_value{kOneAndHalfSeconds});
	check("2m", datadog::config_value{kTwoMinutes});
	check("1h", datadog::config_value{kOneHour});
	check("100us", datadog::config_value{kHundredMicroseconds});
	check("42ns", datadog::config_value{kFortyTwoNanoseconds});
	check("-5s", datadog::config_value{kMinusFiveSeconds});
	check("https://example.org/path#frag",
	      datadog::config_value{boost::urls::url{"https://example.org/path#frag"}});
	check("http://localhost:1234",
	      datadog::config_value{boost::urls::url{"http://localhost:1234"}});
	check("hello", datadog::config_value{std::string{"hello"}});
	check("localhost:1234", datadog::config_value{std::string{"localhost:1234"}});
	check(R"("quoted string")", datadog::config_value{std::string{"quoted string"}});
	check(R"("a\nb")", datadog::config_value{std::string{"a\nb"}});
	check("  20s  # trailing comment\n", datadog::config_value{kTwentySeconds});
}

TEST(ConfigGrammarTest, ArraysAreFlatScalarLists) {
	const auto parsed = datadog::parse_value("[1, 2, 3]");
	ASSERT_TRUE(parsed.has_value()) << datadog::to_string(parsed.error());
	const auto &array = std::get<datadog::config_array>(*parsed);
	ASSERT_EQ(array.size(), 3U);
	EXPECT_EQ(std::get<std::int64_t>(array.at(0)), 1);
	EXPECT_EQ(std::get<std::int64_t>(array.at(2)), 3);
	const auto empty = datadog::parse_value("[]");
	ASSERT_TRUE(empty.has_value());
	EXPECT_TRUE(std::get<datadog::config_array>(*empty).empty());
	const auto mixed = datadog::parse_value("[\"a\", true, 20s, https://x.y]");
	ASSERT_TRUE(mixed.has_value()) << datadog::to_string(mixed.error());
	const auto &elements = std::get<datadog::config_array>(*mixed);
	ASSERT_EQ(elements.size(), 4U);
	EXPECT_EQ(std::get<std::string>(elements.at(0)), "a");
	EXPECT_EQ(std::get<bool>(elements.at(1)), true);
	EXPECT_EQ(std::get<std::chrono::nanoseconds>(elements.at(2)),
	          std::chrono::nanoseconds{20'000'000'000});
	EXPECT_EQ(std::string(std::get<boost::urls::url>(elements.at(3)).buffer()), "https://x.y");
}

TEST(ConfigGrammarTest, HashCommentRules) {
	const auto parsed = datadog::parse_config(
	    "# full-line comment\n"
	    "[foo] # comment after header\n"
	    "a: 1 # inline comment\n"
	    "b: http://host/p#frag\n" // '#' inside a bare token is part of the token
	    "c: \"a#b\"\n");
	ASSERT_TRUE(parsed.has_value()) << datadog::to_string(parsed.error());
	ASSERT_EQ(parsed->sections.size(), 1U);
	const auto &params = parsed->sections.at(0).params;
	ASSERT_EQ(params.size(), 3U);
	EXPECT_EQ(std::get<std::int64_t>(params.at(0).second), 1);
	EXPECT_EQ(std::string(std::get<boost::urls::url>(params.at(1).second).buffer()),
	          "http://host/p#frag");
	EXPECT_EQ(std::get<std::string>(params.at(2).second), "a#b");
}

TEST(ConfigGrammarTest, SyntaxErrorsReportLineAndColumn) {
	const auto missing_colon = datadog::parse_config("[foo]\nbar: 1\nbaz");
	ASSERT_FALSE(missing_colon.has_value());
	EXPECT_EQ(missing_colon.error().line, 3U);
	EXPECT_EQ(missing_colon.error().column, 4U);
	EXPECT_NE(datadog::to_string(missing_colon.error()).find("expecting"), std::string::npos);

	const auto unterminated_header = datadog::parse_config("[foo");
	ASSERT_FALSE(unterminated_header.has_value());
	EXPECT_EQ(unterminated_header.error().line, 1U);
	EXPECT_EQ(unterminated_header.error().column, 5U);

	const auto trailing = datadog::parse_config("[foo]\na: 1\n123\n");
	ASSERT_FALSE(trailing.has_value());
	EXPECT_EQ(trailing.error().line, 3U);
	EXPECT_EQ(trailing.error().column, 1U);
	EXPECT_NE(trailing.error().message.find("trailing"), std::string::npos);

	const auto bad_array = datadog::parse_value("[1, 2");
	ASSERT_FALSE(bad_array.has_value());
	EXPECT_NE(bad_array.error().message.find("']'"), std::string::npos);

	const auto unterminated = datadog::parse_value("\"abc");
	ASSERT_FALSE(unterminated.has_value());
	EXPECT_NE(unterminated.error().message.find("unterminated"), std::string::npos);

	const auto bad_escape = datadog::parse_value(R"("a\qb")");
	ASSERT_FALSE(bad_escape.has_value());
	EXPECT_NE(bad_escape.error().message.find("escape"), std::string::npos);

	const auto empty = datadog::parse_value("   ");
	ASSERT_FALSE(empty.has_value());
}

TEST(ConfigGrammarTest, DuplicateKeysAndSectionsAreErrors) {
	const auto dup_key = datadog::parse_config("[foo]\na: 1\na: 2\n");
	ASSERT_FALSE(dup_key.has_value());
	EXPECT_EQ(dup_key.error().line, 3U);
	EXPECT_EQ(dup_key.error().column, 1U);
	EXPECT_NE(dup_key.error().message.find("duplicate key 'a'"), std::string::npos);

	const auto dup_core = datadog::parse_config("[core]\nx: 1\n[core]\ny: 2\n");
	ASSERT_FALSE(dup_core.has_value());
	EXPECT_EQ(dup_core.error().line, 3U);
	EXPECT_NE(dup_core.error().message.find("duplicate [core]"), std::string::npos);

	const auto dup_name = datadog::parse_config("[bar]\nname: x\n[bar]\nname: x\n");
	ASSERT_FALSE(dup_name.has_value());
	EXPECT_EQ(dup_name.error().line, 3U);
	EXPECT_NE(dup_name.error().message.find("duplicate component name 'x'"), std::string::npos);

	// First [bar] gets the auto name bar#0; the second one explicitly claims bar#0.
	const auto auto_collision = datadog::parse_config("[bar]\na: 1\n[bar]\nname: bar#0\n");
	ASSERT_FALSE(auto_collision.has_value());
	EXPECT_EQ(auto_collision.error().line, 3U);
	EXPECT_NE(auto_collision.error().message.find("duplicate component name 'bar#0'"),
	          std::string::npos);

	const auto bad_name = datadog::parse_config("[bar]\nname: 42\n");
	ASSERT_FALSE(bad_name.has_value());
	EXPECT_EQ(bad_name.error().line, 2U);
	EXPECT_NE(bad_name.error().message.find("must be a string"), std::string::npos);
}

TEST(ConfigGrammarTest, OutOfRangeNumbersAreErrors) {
	const auto big_int = datadog::parse_value("99999999999999999999999");
	ASSERT_FALSE(big_int.has_value());
	EXPECT_NE(big_int.error().message.find("integer out of range"), std::string::npos);

	const auto big_duration = datadog::parse_value("9223372036854775807h");
	ASSERT_FALSE(big_duration.has_value());
	EXPECT_NE(big_duration.error().message.find("duration out of range"), std::string::npos);

	const auto big_real = datadog::parse_value(std::string(400, '9') + ".5");
	ASSERT_FALSE(big_real.has_value());
	EXPECT_NE(big_real.error().message.find("real out of range"), std::string::npos);
}

TEST(ConfigGrammarTest, ToStringRoundTripsThroughTheGrammar) {
	const std::vector<datadog::config_value> values{
	    datadog::config_value{true},
	    datadog::config_value{std::int64_t{-3}},
	    datadog::config_value{1.5},
	    datadog::config_value{std::chrono::nanoseconds{20'000'000'000}},
	    datadog::config_value{boost::urls::url{"https://example.org/x#y"}},
	    datadog::config_value{std::string{"hello world"}},
	    datadog::config_value{datadog::config_array{
	        std::int64_t{1},
	        std::string{"two"},
	        std::chrono::nanoseconds{3'000'000'000},
	    }},
	};
	for (const auto &value : values) {
		const std::string text = datadog::to_string(value);
		const auto reparsed = datadog::parse_value(text);
		ASSERT_TRUE(reparsed.has_value()) << text << ": " << datadog::to_string(reparsed.error());
		EXPECT_EQ(datadog::to_string(*reparsed), text);
	}
}

TEST(ConfigGrammarTest, OccurrenceIndexCountsNamedSectionsToo) {
	// doc 06: n is the 0-based occurrence of the plugin in the FILE, named or not.
	const auto result =
	    datadog::parse_config("[bar]\nname: production\n[bar]\na: 1\n[bar]\nb: 2\n");
	ASSERT_TRUE(result.has_value()) << datadog::to_string(result.error());
	ASSERT_EQ(result->sections.size(), 3U);
	EXPECT_EQ(result->sections.at(0).component_name, "production");
	EXPECT_EQ(result->sections.at(1).component_name, "bar#1");
	EXPECT_EQ(result->sections.at(2).component_name, "bar#2");
	// An explicit name colliding with a later auto name is still a duplicate.
	const auto collision = datadog::parse_config("[bar]\nname: bar#1\n[bar]\na: 1\n");
	ASSERT_FALSE(collision.has_value());
	EXPECT_NE(collision.error().message.find("duplicate component name 'bar#1'"),
	          std::string::npos);
}

TEST(ConfigGrammarTest, SubnormalRealsRoundTrip) {
	// std::stod would throw out_of_range on underflow; the grammar must accept representable
	// subnormals so that to_string() output always re-parses (doc 03).
	const datadog::config_value denormal{std::numeric_limits<double>::denorm_min()};
	const std::string text = datadog::to_string(denormal);
	const auto reparsed = datadog::parse_value(text);
	ASSERT_TRUE(reparsed.has_value()) << text << ": " << datadog::to_string(reparsed.error());
	EXPECT_EQ(*reparsed, denormal);
	// But genuine overflow is still an error.
	const auto huge = datadog::parse_value(std::string(400, '9') + ".5");
	ASSERT_FALSE(huge.has_value());
	EXPECT_NE(huge.error().message.find("real out of range"), std::string::npos);
}

TEST(ConfigGrammarTest, UrlsInArraysKeepTheirTypeAndDelimiters) {
	// IPv6 host: ']' inside the URL must not close the array.
	const auto ipv6 = datadog::parse_value("[http://[::1]:8126]");
	ASSERT_TRUE(ipv6.has_value()) << datadog::to_string(ipv6.error());
	const auto &ipv6_elements = std::get<datadog::config_array>(*ipv6);
	ASSERT_EQ(ipv6_elements.size(), 1U);
	EXPECT_EQ(std::string(std::get<boost::urls::url>(ipv6_elements.at(0)).buffer()),
	          "http://[::1]:8126");
	// Comma-separated URLs are two elements.
	const auto two = datadog::parse_value("[https://a.example, http://b.example]");
	ASSERT_TRUE(two.has_value()) << datadog::to_string(two.error());
	EXPECT_EQ(std::get<datadog::config_array>(*two).size(), 2U);
	// A quoted URL element keeps the URL type, so URLs containing ',' survive re-parsing.
	const auto quoted = datadog::parse_value(R"(["https://example.org/a,b"])");
	ASSERT_TRUE(quoted.has_value()) << datadog::to_string(quoted.error());
	const auto &quoted_elements = std::get<datadog::config_array>(*quoted);
	ASSERT_EQ(quoted_elements.size(), 1U);
	EXPECT_EQ(std::string(std::get<boost::urls::url>(quoted_elements.at(0)).buffer()),
	          "https://example.org/a,b");
	// to_string quotes such URL elements, and the output re-parses to the same value.
	const datadog::config_value with_comma_url{
	    datadog::config_array{boost::urls::url{"https://example.org/a,b"}}};
	const std::string text = datadog::to_string(with_comma_url);
	EXPECT_EQ(text, R"(["https://example.org/a,b"])");
	const auto reparsed = datadog::parse_value(text);
	ASSERT_TRUE(reparsed.has_value()) << text << ": " << datadog::to_string(reparsed.error());
	EXPECT_EQ(*reparsed, with_comma_url);
}

TEST(ConfigGrammarTest, MinNanosecondsDurationRoundTrips) {
	// nanoseconds::min() is -9223372036854775808ns: the magnitude bound must be sign-aware.
	const datadog::config_value minimum{std::chrono::nanoseconds::min()};
	const std::string text = datadog::to_string(minimum);
	EXPECT_EQ(text, "-9223372036854775808ns");
	const auto reparsed = datadog::parse_value(text);
	ASSERT_TRUE(reparsed.has_value()) << text << ": " << datadog::to_string(reparsed.error());
	EXPECT_EQ(*reparsed, minimum);
	// One nanosecond more negative is out of range.
	const auto too_small = datadog::parse_value("-9223372036854775809ns");
	ASSERT_FALSE(too_small.has_value());
	EXPECT_NE(too_small.error().message.find("duration out of range"), std::string::npos);
}

TEST(ConfigGrammarTest, UrlLookingStringsInArraysStayStrings) {
	// A string element that looks like a URL must round-trip as a STRING, not as a URL.
	const datadog::config_value url_like_string{
	    datadog::config_array{std::string{"https://example.org"}}};
	const std::string text = datadog::to_string(url_like_string);
	const auto reparsed = datadog::parse_value(text);
	ASSERT_TRUE(reparsed.has_value()) << text << ": " << datadog::to_string(reparsed.error());
	EXPECT_EQ(*reparsed, url_like_string);
	const auto &elements = std::get<datadog::config_array>(*reparsed);
	ASSERT_EQ(elements.size(), 1U);
	EXPECT_TRUE(std::holds_alternative<std::string>(elements.at(0)));
	// While a real URL element with a ',' still round-trips as a URL (previous test).
}

// --- Logging (doc 04) ---

namespace {

std::string read_whole_file(const std::filesystem::path &path) {
	const std::ifstream stream{path};
	std::ostringstream content;
	content << stream.rdbuf();
	return content.str();
}

} // namespace

TEST(LogTargetTest, ParsesAllKinds) {
	const auto stderr_target = datadog::parse_log_target("stderr");
	ASSERT_TRUE(stderr_target.has_value());
	EXPECT_EQ(stderr_target->kind, datadog::log_target_kind::stderr);

	const auto journald_target = datadog::parse_log_target("journald");
	ASSERT_TRUE(journald_target.has_value());
	EXPECT_EQ(journald_target->kind, datadog::log_target_kind::journald);

	const auto file_target = datadog::parse_log_target("file:/var/log/datadog/app.log");
	ASSERT_TRUE(file_target.has_value());
	EXPECT_EQ(file_target->kind, datadog::log_target_kind::file);
	EXPECT_EQ(file_target->detail, "/var/log/datadog/app.log");

	const auto syslog_target = datadog::parse_log_target("syslog:example.org:601");
	ASSERT_TRUE(syslog_target.has_value());
	EXPECT_EQ(syslog_target->kind, datadog::log_target_kind::syslog);
	EXPECT_EQ(syslog_target->detail, "example.org");
	EXPECT_EQ(syslog_target->port, 601);

	// The port is optional and defaults to 514.
	const auto default_port = datadog::parse_log_target("syslog:example.org");
	ASSERT_TRUE(default_port.has_value());
	EXPECT_EQ(default_port->port, datadog::kDefaultSyslogPort);
}

TEST(LogTargetTest, RejectsBadSpecs) {
	for (const std::string_view bad : {
	         "",
	         "foo",
	         "file:",
	         "syslog:",
	         "syslog:host:",
	         "syslog:host:0",
	         "syslog:host:65536",
	         "syslog:host:4294967297", // wraps to 1 if the accumulator is not checked
	         "syslog:host:abc",
	         "syslog:host:12x",
	     }) {
		EXPECT_FALSE(datadog::parse_log_target(bad).has_value()) << bad;
	}
}

TEST(LogTargetTest, ToStringRoundTrips) {
	for (const std::string_view spec :
	     {"stderr", "journald", "file:/tmp/x.log", "syslog:example.org:601"}) {
		const auto parsed = datadog::parse_log_target(spec);
		ASSERT_TRUE(parsed.has_value()) << spec;
		EXPECT_EQ(datadog::to_string(*parsed), spec);
	}
}

TEST(LoggingConfigTest, DefaultsWhenCoreSectionIsEmpty) {
	const auto config = datadog::logging_config_from_params({});
	ASSERT_TRUE(config.has_value());
	EXPECT_EQ(config->target.kind, datadog::log_target_kind::stderr);
	EXPECT_FALSE(config->drop_on_overflow);
}

TEST(LoggingConfigTest, ReadsLogTargetAndLogQueueAndIgnoresOtherKeys) {
	const datadog::config_params params{
	    {"log_target", std::string{"journald"}},
	    {"log_queue", std::string{"drop_on_overflow"}},
	    {"log_level", std::string{"debug"}},
	    {"threads", std::int64_t{4}},
	    {"socket", std::string{"/run/datadog/datadog.sock"}},
	};
	const auto config = datadog::logging_config_from_params(params);
	ASSERT_TRUE(config.has_value());
	EXPECT_EQ(config->target.kind, datadog::log_target_kind::journald);
	EXPECT_TRUE(config->drop_on_overflow);
	EXPECT_EQ(config->level, datadog::severity::debug);
}

TEST(LoggingConfigTest, RejectsBadLogLevel) {
	const auto bad_level =
	    datadog::logging_config_from_params({{"log_level", std::string{"verbose"}}});
	EXPECT_FALSE(bad_level.has_value());
}

TEST(LoggingConfigTest, StartLoggingAppliesCoreLogLevel) {
	datadog::logging_config config{};
	config.level = datadog::severity::warning;
	const auto started = datadog::start_logging(config);
	ASSERT_TRUE(started.has_value()) << started.error();
	EXPECT_EQ(datadog::core_log_level().load_value(), datadog::severity::warning);
	datadog::stop_logging();
	datadog::core_log_level().store_value(datadog::severity::info); // restore the default
}

TEST(LoggingTest, UnresolvableSyslogHostIsAConfigErrorNotAnException) {
	// set_target_address resolves the host synchronously and throws on failure; start_logging
	// must report it as std::unexpected instead (doc 04).
	const auto parsed = datadog::parse_log_target("syslog:nonexistent.invalid:514");
	ASSERT_TRUE(parsed.has_value());
	datadog::logging_config config{};
	config.target = *parsed;
	const auto started = datadog::start_logging(config);
	ASSERT_FALSE(started.has_value());
	EXPECT_NE(started.error().find("log_target"), std::string::npos);
}

TEST(LoggingConfigTest, RejectsBadValues) {
	const auto bad_target_type =
	    datadog::logging_config_from_params({{"log_target", std::int64_t{42}}});
	EXPECT_FALSE(bad_target_type.has_value());
	const auto bad_target =
	    datadog::logging_config_from_params({{"log_target", std::string{"carrier-pigeon"}}});
	ASSERT_FALSE(bad_target.has_value());
	EXPECT_NE(bad_target.error().find("log_target"), std::string::npos);
	const auto bad_queue =
	    datadog::logging_config_from_params({{"log_queue", std::string{"block"}}});
	EXPECT_FALSE(bad_queue.has_value());
	const auto bad_queue_type = datadog::logging_config_from_params({{"log_queue", true}});
	EXPECT_FALSE(bad_queue_type.has_value());
}

TEST(SyslogPriorityTest, MapsAllLevels) {
	// RFC3164 priorities: debug=7, info=6, warning=4, error=3, critical=2.
	constexpr int kExpectedDebug = 7;
	constexpr int kExpectedInfo = 6;
	constexpr int kExpectedWarning = 4;
	constexpr int kExpectedError = 3;
	constexpr int kExpectedCritical = 2;
	EXPECT_EQ(datadog::syslog_priority(datadog::severity::trace), kExpectedDebug);
	EXPECT_EQ(datadog::syslog_priority(datadog::severity::debug), kExpectedDebug);
	EXPECT_EQ(datadog::syslog_priority(datadog::severity::info), kExpectedInfo);
	EXPECT_EQ(datadog::syslog_priority(datadog::severity::warning), kExpectedWarning);
	EXPECT_EQ(datadog::syslog_priority(datadog::severity::error), kExpectedError);
	EXPECT_EQ(datadog::syslog_priority(datadog::severity::critical), kExpectedCritical);
}

TEST(SyslogPriorityTest, Rfc3164PriEncodesUserFacility) {
	// RFC3164 PRI = facility * 8 + severity; the local /dev/log line uses the user facility (1),
	// so an info record is <14>, not <6> (which would denote a kernel message).
	EXPECT_EQ((datadog::detail::kSyslogUserFacility * 8) +
	              datadog::syslog_priority(datadog::severity::info),
	          14);
	EXPECT_EQ((datadog::detail::kSyslogUserFacility * 8) +
	              datadog::syslog_priority(datadog::severity::critical),
	          10);
}

TEST(CoreLogLevelTest, DefaultsToInfoAndIsHotChangeable) {
	EXPECT_EQ(datadog::core_log_level().load_value(), datadog::severity::info);
	datadog::core_log_level().store_value(datadog::severity::warning);
	EXPECT_EQ(datadog::core_log_level().load_value(), datadog::severity::warning);
	datadog::core_log_level().store_value(datadog::severity::info); // restore the default
}

TEST(LoggingTest, StderrTargetStartsAndStops) {
	const auto started = datadog::start_logging(datadog::logging_config{});
	ASSERT_TRUE(started.has_value()) << started.error();
	datadog::stop_logging();
}

TEST(LoggingTest, FileTargetFiltersByHotLevelAndFlushesOnStop) {
	const auto path = std::filesystem::temp_directory_path() / "datadog-core-test-hot-level.log";
	std::filesystem::remove(path);
	datadog::logging_config config{};
	config.target = datadog::log_target{
	    .kind = datadog::log_target_kind::file,
	    .detail = path.string(),
	    .port = datadog::kDefaultSyslogPort,
	};
	const auto started = datadog::start_logging(config);
	ASSERT_TRUE(started.has_value()) << started.error();

	datadog::config_atomic<datadog::severity> level{datadog::severity::info};
	auto logger = datadog::make_component_logger("test-comp", level);
	BOOST_LOG_SEV(logger, datadog::severity::debug) << "hidden-debug";
	BOOST_LOG_SEV(logger, datadog::severity::info) << "visible-info";
	level.store_value(datadog::severity::debug); // hot change, visible on the next record
	BOOST_LOG_SEV(logger, datadog::severity::debug) << "now-visible-debug";
	datadog::stop_logging(); // flush drains the queue before the file is read

	const std::string content = read_whole_file(path);
	EXPECT_NE(content.find("[info] [test-comp] visible-info"), std::string::npos);
	EXPECT_NE(content.find("now-visible-debug"), std::string::npos);
	EXPECT_EQ(content.find("hidden-debug"), std::string::npos);
	std::filesystem::remove(path);
}

namespace {
// ~1 KiB per record; the rotation size is 16 MiB, so this many records force >= 1 rotation.
constexpr std::size_t kRotationFloodPadding = 1024;
constexpr int kRotationFloodRecords = 17000;

void flood_file_target(const datadog::logging_config &config, const std::string &marker) {
	const auto started = datadog::start_logging(config);
	ASSERT_TRUE(started.has_value()) << started.error();
	datadog::config_atomic<datadog::severity> level{datadog::severity::info};
	auto logger = datadog::make_component_logger("rotation", level);
	const std::string padding(kRotationFloodPadding, 'x');
	for (int i = 0; i < kRotationFloodRecords; ++i) {
		BOOST_LOG_SEV(logger, datadog::severity::info) << marker << ' ' << i << ' ' << padding;
	}
	datadog::stop_logging(); // flush drains the queue before the files are inspected
}
} // namespace

TEST(LoggingTest, FileTargetRotationCounterResumesAcrossRestarts) {
	// After at least one rotation, a restart must not reset the %N counter to 0: the next
	// rotation has to write a NEW archive "<path>.1", not overwrite the existing "<path>.0".
	const auto dir = std::filesystem::temp_directory_path() / "datadog-core-test-rotation";
	std::filesystem::remove_all(dir);
	std::filesystem::create_directories(dir);
	const auto path = dir / "app.log";
	datadog::logging_config config{};
	config.target = datadog::log_target{
	    .kind = datadog::log_target_kind::file,
	    .detail = path.string(),
	    .port = datadog::kDefaultSyslogPort,
	};

	flood_file_target(config, "first-boot"); // rotates at least once -> <path>.0 created
	const auto archive0 = dir / "app.log.0";
	ASSERT_TRUE(std::filesystem::exists(archive0));
	const std::string first_archive_content = read_whole_file(archive0);
	EXPECT_NE(first_archive_content.find("first-boot"), std::string::npos);

	flood_file_target(config, "second-boot"); // must rotate to a new archive, not overwrite .0
	EXPECT_EQ(read_whole_file(archive0), first_archive_content)
	    << "archive <path>.0 was overwritten";
	EXPECT_TRUE(std::filesystem::exists(dir / "app.log.1")) << "no new archive <path>.1 created";
	std::filesystem::remove_all(dir);
}

TEST(LoggingTest, FileTargetAppendsAcrossRestarts) {
	const auto path = std::filesystem::temp_directory_path() / "datadog-core-test-restart.log";
	std::filesystem::remove(path);
	datadog::logging_config config{};
	config.target = datadog::log_target{
	    .kind = datadog::log_target_kind::file,
	    .detail = path.string(),
	    .port = datadog::kDefaultSyslogPort,
	};

	const auto emit_marker = [&config](const std::string &marker) {
		const auto started = datadog::start_logging(config);
		ASSERT_TRUE(started.has_value()) << started.error();
		datadog::config_atomic<datadog::severity> level{datadog::severity::info};
		auto logger = datadog::make_component_logger("restart", level);
		BOOST_LOG_SEV(logger, datadog::severity::info) << marker;
		datadog::stop_logging(); // flush drains the queue before the file is read
	};
	emit_marker("first-boot");
	emit_marker("second-boot"); // a restart must append, not truncate

	const std::string content = read_whole_file(path);
	EXPECT_NE(content.find("first-boot"), std::string::npos);
	EXPECT_NE(content.find("second-boot"), std::string::npos);
	std::filesystem::remove(path);
}

TEST(LoggingTest, UnboundedQueueDrainsEveryRecordOnStop) {
	constexpr std::size_t kRecordCount = 2000;
	const auto path = std::filesystem::temp_directory_path() / "datadog-core-test-flood.log";
	std::filesystem::remove(path);
	datadog::logging_config config{};
	config.target = datadog::log_target{
	    .kind = datadog::log_target_kind::file,
	    .detail = path.string(),
	    .port = datadog::kDefaultSyslogPort,
	};
	const auto started = datadog::start_logging(config);
	ASSERT_TRUE(started.has_value()) << started.error();

	datadog::config_atomic<datadog::severity> level{datadog::severity::trace};
	auto logger = datadog::make_component_logger("flood", level);
	// Enqueueing into an unbounded queue never blocks; stop_logging() must drain all of it.
	for (std::size_t index = 0; index < kRecordCount; ++index) {
		BOOST_LOG_SEV(logger, datadog::severity::info) << "line-" << index;
	}
	datadog::stop_logging();

	const std::string content = read_whole_file(path);
	EXPECT_EQ(static_cast<std::size_t>(std::ranges::count(content, '\n')), kRecordCount);
	EXPECT_NE(content.find("line-" + std::to_string(kRecordCount - 1)), std::string::npos);
	std::filesystem::remove(path);
}

TEST(LoggingTest, DropOnOverflowQueueStartsAndStops) {
	const auto path = std::filesystem::temp_directory_path() / "datadog-core-test-bounded.log";
	std::filesystem::remove(path);
	datadog::logging_config config{};
	config.target = datadog::log_target{
	    .kind = datadog::log_target_kind::file,
	    .detail = path.string(),
	    .port = datadog::kDefaultSyslogPort,
	};
	config.drop_on_overflow = true;
	const auto started = datadog::start_logging(config);
	ASSERT_TRUE(started.has_value()) << started.error();

	datadog::config_atomic<datadog::severity> level{datadog::severity::trace};
	auto logger = datadog::make_component_logger("bounded", level);
	constexpr std::size_t kRecordCount = 100;
	for (std::size_t index = 0; index < kRecordCount; ++index) {
		BOOST_LOG_SEV(logger, datadog::severity::info) << "line-" << index;
	}
	datadog::stop_logging();

	const std::string content = read_whole_file(path);
	const auto lines = static_cast<std::size_t>(std::ranges::count(content, '\n'));
	EXPECT_GE(lines, 1U);
	EXPECT_LE(lines, kRecordCount);
	std::filesystem::remove(path);
}

TEST(LoggingTest, JournaldTargetStartsThroughTheFallbackChain) {
	// With libsystemd and /run/systemd/journal/socket present this uses the native journal
	// backend; otherwise it falls back to /dev/log or stderr (doc 04). Either way it must
	// start, accept a record and stop cleanly.
	const auto parsed = datadog::parse_log_target("journald");
	ASSERT_TRUE(parsed.has_value());
	datadog::logging_config config{};
	config.target = *parsed;
	const auto started = datadog::start_logging(config);
	ASSERT_TRUE(started.has_value()) << started.error();

	datadog::config_atomic<datadog::severity> level{datadog::severity::info};
	auto logger = datadog::make_component_logger("journald-test", level);
	BOOST_LOG_SEV(logger, datadog::severity::info) << "journald smoke record";
	datadog::stop_logging();
}

TEST(LoggingTest, DevLogBackendConnectsToARealSocket) {
	namespace asio = boost::asio;
	const auto path = std::filesystem::temp_directory_path() / "datadog-core-test-dev-log.sock";
	std::filesystem::remove(path);
	asio::io_context io_context;
	asio::local::datagram_protocol::socket receiver(io_context, asio::local::datagram_protocol());
	// Throwing overloads: a bind failure fails the test with the system_error message.
	receiver.bind(asio::local::datagram_protocol::endpoint(path.string()));

	const datadog::detail::dev_log_backend backend(path);
	EXPECT_TRUE(backend.connected());
	// consume() sends on a non-blocking socket: a receiver that stopped draining must never
	// block the feeding thread.
	EXPECT_TRUE(backend.non_blocking());

	receiver.close();
	std::filesystem::remove(path);
}

TEST(LoggingTest, DevLogBackendReportsAStaleOrMissingSocket) {
	// A socket path that exists but refuses connections (or does not exist at all) must be
	// reported through connected() so start_logging() falls back to stderr instead of
	// silently dropping every record (doc 04).
	const auto missing = std::filesystem::temp_directory_path() / "datadog-core-test-no-such.sock";
	std::filesystem::remove(missing);
	EXPECT_FALSE(datadog::detail::dev_log_backend(missing).connected());

	const auto regular_file =
	    std::filesystem::temp_directory_path() / "datadog-core-test-not-a-socket";
	{
		std::ofstream stream{regular_file};
		stream << "not a socket";
	}
	EXPECT_FALSE(datadog::detail::dev_log_backend(regular_file).connected());
	std::filesystem::remove(regular_file);
}

TEST(LoggingTest, RemoteSyslogTargetStarts) {
	const auto parsed = datadog::parse_log_target("syslog:127.0.0.1:514");
	ASSERT_TRUE(parsed.has_value());
	datadog::logging_config config{};
	config.target = *parsed;
	const auto started = datadog::start_logging(config);
	ASSERT_TRUE(started.has_value()) << started.error();

	datadog::config_atomic<datadog::severity> level{datadog::severity::info};
	auto logger = datadog::make_component_logger("syslog-test", level);
	BOOST_LOG_SEV(logger, datadog::severity::info) << "syslog smoke record";
	datadog::stop_logging();
}

TEST(LoggingTest, FileTargetRejectsRelativePaths) {
	const auto parsed = datadog::parse_log_target("file:relative.log");
	ASSERT_TRUE(parsed.has_value());
	datadog::logging_config config{};
	config.target = *parsed;
	const auto started = datadog::start_logging(config);
	ASSERT_FALSE(started.has_value());
	EXPECT_NE(started.error().find("absolute"), std::string::npos);
}

namespace {

// Directory of the test plugin .so files: they are built next to the test executable.
std::filesystem::path test_plugin_dir() {
	std::error_code err_code;
	const auto exe = std::filesystem::canonical("/proc/self/exe", err_code);
	return err_code ? std::filesystem::current_path() : exe.parent_path();
}

bool maps_contain(std::string_view needle) {
	std::ifstream maps{"/proc/self/maps"};
	std::string line;
	while (std::getline(maps, line)) {
		if (line.contains(needle)) {
			return true;
		}
	}
	return false;
}

// Loads a plugin or fails the test with the load error message.
[[nodiscard]] std::shared_ptr<const datadog::plugin_descriptor>
must_load(datadog::plugin_registry &registry, std::string_view name) {
	const auto handle = registry.load(name);
	if (!handle) {
		ADD_FAILURE() << datadog::to_string(handle.error());
		return nullptr;
	}
	return *handle;
}

constexpr std::string_view kGoodPlugin = "test_plugin";
constexpr std::string_view kBadAbiPlugin = "test_plugin_bad_abi";
constexpr std::string_view kNoDescriptorPlugin = "test_plugin_no_descriptor";

} // namespace

TEST(PluginErrorTest, ToStringContainsCodeAndMessage) {
	const datadog::plugin_error error{
	    .code = datadog::plugin_error_code::abi_mismatch,
	    .message = "version 2 != 1",
	};
	const auto text = datadog::to_string(error);
	EXPECT_NE(text.find("abi_mismatch"), std::string::npos);
	EXPECT_NE(text.find("version 2 != 1"), std::string::npos);
	EXPECT_EQ(datadog::to_string(datadog::plugin_error_code::not_found), "not_found");
}

TEST(PluginNameValidationTest, ValidatesCharset) {
	EXPECT_TRUE(datadog::is_valid_plugin_name("foo"));
	EXPECT_TRUE(datadog::is_valid_plugin_name("log_receiver_file-2"));
	EXPECT_FALSE(datadog::is_valid_plugin_name(""));
	EXPECT_FALSE(datadog::is_valid_plugin_name("a/b"));
	EXPECT_FALSE(datadog::is_valid_plugin_name("../x"));
	EXPECT_FALSE(datadog::is_valid_plugin_name("a b"));
	EXPECT_FALSE(datadog::is_valid_plugin_name("a.so"));
}

TEST(PluginRegistryTest, InstalledPluginsListsTheSearchPathAsTheAllowlist) {
	const datadog::plugin_registry registry({test_plugin_dir()});
	const auto installed = registry.installed_plugins();
	for (const auto name : {
	         std::string_view{"test_plugin"},
	         std::string_view{"test_plugin_bad_abi"},
	         std::string_view{"test_plugin_no_descriptor"},
	         std::string_view{"test_plugin_stay"},
	     }) {
		EXPECT_TRUE(std::ranges::find(installed, name) != installed.end()) << name;
	}
	// A name that is charset-valid but not installed is not in the allowlist.
	EXPECT_TRUE(std::ranges::find(installed, std::string_view{"no_such_plugin"}) ==
	            installed.end());
}

TEST(PluginRegistryPathTest, CorePluginPathWinsAndSplitsOnColons) {
	const datadog::config_params core{
	    {"plugin_path", std::string{"/opt/a:/opt/b:"}},
	    {"log_level", std::string{"debug"}},
	};
	const auto resolved =
	    datadog::plugin_registry::resolve_search_path(core, std::string_view{"/env/x"});
	ASSERT_EQ(resolved.size(), 2U);
	EXPECT_EQ(resolved.at(0), std::filesystem::path{"/opt/a"});
	EXPECT_EQ(resolved.at(1), std::filesystem::path{"/opt/b"});
}

TEST(PluginRegistryPathTest, EnvironmentValueIsUsedWhenCoreHasNoPluginPath) {
	const auto resolved =
	    datadog::plugin_registry::resolve_search_path({}, std::string_view{"/env/x:/env/y"});
	ASSERT_EQ(resolved.size(), 2U);
	EXPECT_EQ(resolved.at(0), std::filesystem::path{"/env/x"});
	EXPECT_EQ(resolved.at(1), std::filesystem::path{"/env/y"});
}

TEST(PluginRegistryPathTest, NonStringPluginPathFallsThroughToEnvironment) {
	const datadog::config_params core{{"plugin_path", std::int64_t{42}}};
	const auto resolved =
	    datadog::plugin_registry::resolve_search_path(core, std::string_view{"/env/z"});
	ASSERT_EQ(resolved.size(), 1U);
	EXPECT_EQ(resolved.at(0), std::filesystem::path{"/env/z"});
}

TEST(PluginRegistryPathTest, EmptyEnvironmentValueFallsThroughToTheDefault) {
	const auto resolved = datadog::plugin_registry::resolve_search_path({}, std::string_view{""});
	ASSERT_EQ(resolved.size(), 1U);
	EXPECT_EQ(resolved.at(0), std::filesystem::path{std::string{datadog::kDefaultPluginDir}});
}

TEST(PluginRegistryPathTest, NoEnvironmentValueUsesTheCompiledDefault) {
	const auto resolved = datadog::plugin_registry::resolve_search_path({}, std::nullopt);
	ASSERT_EQ(resolved.size(), 1U);
	EXPECT_EQ(resolved.at(0), std::filesystem::path{std::string{datadog::kDefaultPluginDir}});
}

TEST(PluginRegistryPathTest, EnvironmentReadingOverloadReturnsANonEmptyPath) {
	const auto resolved = datadog::plugin_registry::resolve_search_path({});
	EXPECT_FALSE(resolved.empty());
}

TEST(PluginRegistryTest, LoadReturnsRefcountedDescriptorHandle) {
	datadog::plugin_registry registry({test_plugin_dir()});
	const auto handle = must_load(registry, kGoodPlugin);
	ASSERT_NE(handle, nullptr);
	EXPECT_EQ(handle->name, kGoodPlugin);
	EXPECT_EQ(handle->abi_version, datadog::kPluginAbiVersion);
	EXPECT_TRUE(registry.is_loaded(kGoodPlugin));
	EXPECT_EQ(registry.loaded_count(), 1U);
	const auto schema = handle->describe_config();
	ASSERT_EQ(schema.fields.size(), 3U); // log_level (base class) + enabled + count
	EXPECT_EQ(schema.fields.at(0).name, "log_level");
	EXPECT_EQ(schema.fields.at(1).name, "enabled");
	EXPECT_EQ(schema.fields.at(2).name, "count");
}

TEST(PluginRegistryTest, LoadingTwiceSharesOneHandle) {
	datadog::plugin_registry registry({test_plugin_dir()});
	const auto first = must_load(registry, kGoodPlugin);
	const auto second = must_load(registry, kGoodPlugin);
	ASSERT_NE(first, nullptr);
	ASSERT_NE(second, nullptr);
	EXPECT_EQ(first, second);
	EXPECT_EQ(registry.loaded_count(), 1U);
}

TEST(PluginRegistryTest, ReleaseDropsTheRegistryHandle) {
	datadog::plugin_registry registry({test_plugin_dir()});
	{
		const auto handle = must_load(registry, kGoodPlugin);
		ASSERT_NE(handle, nullptr);
		EXPECT_TRUE(maps_contain("libtest_plugin.so")); // dlopen happened
		registry.release(kGoodPlugin);
		EXPECT_FALSE(registry.is_loaded(kGoodPlugin));
		EXPECT_EQ(registry.loaded_count(), 0U);
		// The test still holds one handle copy: no dlclose yet, the library stays mapped.
		EXPECT_TRUE(maps_contain("libtest_plugin.so"));
	}
	// When the last handle copy dies, Boost.Dll calls dlclose (doc 02). Whether the mapping then
	// disappears depends on DF_1_NODELETE propagation (libsystemd, sanitizer runtimes), so it is
	// not asserted here.
}

TEST(PluginRegistryTest, ReloadAfterFullReleaseWorks) {
	datadog::plugin_registry registry({test_plugin_dir()});
	{
		const auto handle = must_load(registry, kGoodPlugin);
		ASSERT_NE(handle, nullptr);
		registry.release(kGoodPlugin);
	}
	const auto reloaded = must_load(registry, kGoodPlugin);
	ASSERT_NE(reloaded, nullptr);
	EXPECT_EQ(reloaded->name, kGoodPlugin);
	EXPECT_EQ(registry.loaded_count(), 1U);
}

TEST(PluginRegistryTest, AbiMismatchIsRejected) {
	datadog::plugin_registry registry({test_plugin_dir()});
	const auto result = registry.load(kBadAbiPlugin);
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, datadog::plugin_error_code::abi_mismatch);
	EXPECT_NE(datadog::to_string(result.error()).find("ABI"), std::string::npos);
	EXPECT_EQ(registry.loaded_count(), 0U);
}

TEST(PluginRegistryTest, MissingDescriptorIsRejected) {
	datadog::plugin_registry registry({test_plugin_dir()});
	const auto result = registry.load(kNoDescriptorPlugin);
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, datadog::plugin_error_code::missing_descriptor);
	EXPECT_NE(result.error().message.find(datadog::kPluginDescriptorSymbol), std::string::npos);
	EXPECT_EQ(registry.loaded_count(), 0U);
}

TEST(PluginRegistryTest, DescriptorNameMismatchIsRejected) {
	// A copy of libtest_plugin.so under another file name: the file is found, but the exported
	// descriptor still says "test_plugin".
	const auto dir = std::filesystem::temp_directory_path() / "datadog_test_name_mismatch";
	std::filesystem::create_directories(dir);
	std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
	                             std::filesystem::perm_options::replace);
	std::filesystem::copy_file(test_plugin_dir() / "libtest_plugin.so", dir / "libother_name.so",
	                           std::filesystem::copy_options::overwrite_existing);
	datadog::plugin_registry registry({dir});
	const auto result = registry.load("other_name");
	std::filesystem::remove_all(dir);
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, datadog::plugin_error_code::name_mismatch);
	EXPECT_NE(result.error().message.find("test_plugin"), std::string::npos);
	EXPECT_EQ(registry.loaded_count(), 0U);
}

TEST(PluginRegistryTest, LibPrefixedNameProbesTheDoublyDecoratedFile) {
	// A plugin logically named "libfoo" is built as liblibfoo.so: load("libfoo") must probe
	// liblibfoo.so (decorate() alone would probe libfoo.so, the plugin named "foo").
	const auto dir = std::filesystem::temp_directory_path() / "datadog_test_lib_prefix";
	std::filesystem::remove_all(dir);
	std::filesystem::create_directories(dir);
	std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
	                             std::filesystem::perm_options::replace);
	std::filesystem::copy_file(test_plugin_dir() / "libtest_plugin.so", dir / "liblibfoo.so",
	                           std::filesystem::copy_options::overwrite_existing);
	datadog::plugin_registry registry({dir});
	const auto result = registry.load("libfoo");
	const auto wrong = registry.load("foo");
	std::filesystem::remove_all(dir);
	// liblibfoo.so was found (the descriptor name check then rejects it), libfoo.so was not.
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, datadog::plugin_error_code::name_mismatch);
	ASSERT_FALSE(wrong.has_value());
	EXPECT_EQ(wrong.error().code, datadog::plugin_error_code::not_found);
}

TEST(PluginRegistryTest, UnknownPluginIsNotFound) {
	datadog::plugin_registry registry({test_plugin_dir()});
	const auto result = registry.load("definitely_not_a_plugin_42");
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, datadog::plugin_error_code::not_found);
	EXPECT_NE(result.error().message.find(test_plugin_dir().string()), std::string::npos);
}

TEST(PluginRegistryTest, InvalidNamesAreRejected) {
	datadog::plugin_registry registry({test_plugin_dir()});
	constexpr std::array<std::string_view, 5> invalid_names{
	    "", "../escape", "a/b", "foo.so", "foo bar",
	};
	for (const auto name : invalid_names) {
		const auto result = registry.load(name);
		ASSERT_FALSE(result.has_value()) << name;
		EXPECT_EQ(result.error().code, datadog::plugin_error_code::invalid_name) << name;
	}
	EXPECT_EQ(registry.loaded_count(), 0U);
}

TEST(PluginRegistryTest, UnreadableSearchDirectoryIsALoadErrorNotNotFound) {
	// A failed exists() probe (e.g. EACCES) must not be silently reported as not_found.
	// Skipped when running as root: root bypasses directory permissions, so no probe error.
	if (::geteuid() == 0) {
		GTEST_SKIP() << "running as root: directory permissions are not enforced";
	}
	const auto dir = std::filesystem::temp_directory_path() / "datadog_test_unreadable_dir";
	std::filesystem::remove_all(dir);
	std::filesystem::create_directories(dir);
	std::filesystem::copy_file(test_plugin_dir() / "libtest_plugin.so", dir / "libtest_plugin.so",
	                           std::filesystem::copy_options::overwrite_existing);
	std::filesystem::permissions(dir, std::filesystem::perms::none,
	                             std::filesystem::perm_options::replace);
	datadog::plugin_registry registry({dir});
	const auto result = registry.load(kGoodPlugin);
	std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
	                             std::filesystem::perm_options::replace);
	std::filesystem::remove_all(dir);
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, datadog::plugin_error_code::load_failed);
	EXPECT_EQ(registry.loaded_count(), 0U);
}

TEST(PluginRegistryTest, CorruptLibraryFileIsALoadFailure) {
	const auto dir = std::filesystem::temp_directory_path() / "datadog_test_broken_plugin";
	std::filesystem::create_directories(dir);
	std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
	                             std::filesystem::perm_options::replace);
	const auto broken = dir / "libtest_plugin_broken.so";
	{
		std::ofstream out{broken};
		out << "not an ELF file";
	}
	datadog::plugin_registry registry({dir});
	const auto result = registry.load("test_plugin_broken");
	std::filesystem::remove_all(dir);
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, datadog::plugin_error_code::load_failed);
}

TEST(PluginRegistryTest, WorldWritablePluginDirectoryIsRejected) {
	const auto dir = std::filesystem::temp_directory_path() / "datadog_test_untrusted_dir";
	std::filesystem::remove_all(dir);
	std::filesystem::create_directories(dir);
	std::filesystem::copy_file(test_plugin_dir() / "libtest_plugin.so", dir / "libtest_plugin.so",
	                           std::filesystem::copy_options::overwrite_existing);
	// A directory writable by group/other would let any local user plant a plugin (CWE-829).
	std::filesystem::permissions(dir,
	                             std::filesystem::perms::owner_all |
	                                 std::filesystem::perms::group_write |
	                                 std::filesystem::perms::others_write,
	                             std::filesystem::perm_options::replace);
	datadog::plugin_registry registry({dir});
	const auto result = registry.load(kGoodPlugin);
	std::filesystem::remove_all(dir);
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, datadog::plugin_error_code::untrusted_location);
	EXPECT_NE(result.error().message.find("writable"), std::string::npos);
	EXPECT_EQ(registry.loaded_count(), 0U);
}

TEST(PluginRegistryTest, WorldWritablePluginFileIsRejected) {
	const auto dir = std::filesystem::temp_directory_path() / "datadog_test_untrusted_file";
	std::filesystem::remove_all(dir);
	std::filesystem::create_directories(dir);
	std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
	                             std::filesystem::perm_options::replace);
	const auto plugin = dir / "libtest_plugin.so";
	std::filesystem::copy_file(test_plugin_dir() / "libtest_plugin.so", plugin,
	                           std::filesystem::copy_options::overwrite_existing);
	std::filesystem::permissions(plugin,
	                             std::filesystem::perms::owner_all |
	                                 std::filesystem::perms::group_write |
	                                 std::filesystem::perms::others_write,
	                             std::filesystem::perm_options::replace);
	datadog::plugin_registry registry({dir});
	const auto result = registry.load(kGoodPlugin);
	std::filesystem::remove_all(dir);
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, datadog::plugin_error_code::untrusted_location);
	EXPECT_EQ(registry.loaded_count(), 0U);
}

TEST(PluginRegistryTest, SymlinkedCandidateIsRejected) {
	const auto dir = std::filesystem::temp_directory_path() / "datadog_test_symlink_file";
	std::filesystem::remove_all(dir);
	std::filesystem::create_directories(dir);
	std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
	                             std::filesystem::perm_options::replace);
	// A symlink pointing at the real plugin (or dangling) must be rejected, not followed.
	std::filesystem::create_symlink(test_plugin_dir() / "libtest_plugin.so",
	                                dir / "libtest_plugin.so");
	std::filesystem::create_symlink(dir / "no_such_target.so", dir / "libdangling.so");
	datadog::plugin_registry registry({dir});
	const auto linked = registry.load(kGoodPlugin);
	const auto dangling = registry.load("dangling");
	std::filesystem::remove_all(dir);
	ASSERT_FALSE(linked.has_value());
	EXPECT_EQ(linked.error().code, datadog::plugin_error_code::untrusted_location);
	ASSERT_FALSE(dangling.has_value());
	EXPECT_EQ(dangling.error().code, datadog::plugin_error_code::untrusted_location);
	EXPECT_EQ(registry.loaded_count(), 0U);
}

TEST(PluginRegistryTest, SymlinkedAncestorDirectoryIsRejected) {
	const auto real_dir = std::filesystem::temp_directory_path() / "datadog_test_symlink_real";
	const auto link_dir = std::filesystem::temp_directory_path() / "datadog_test_symlink_link";
	std::filesystem::remove_all(real_dir);
	std::filesystem::remove_all(link_dir);
	std::filesystem::create_directories(real_dir);
	std::filesystem::permissions(real_dir, std::filesystem::perms::owner_all,
	                             std::filesystem::perm_options::replace);
	std::filesystem::copy_file(test_plugin_dir() / "libtest_plugin.so",
	                           real_dir / "libtest_plugin.so",
	                           std::filesystem::copy_options::overwrite_existing);
	std::filesystem::create_symlink(real_dir, link_dir);
	datadog::plugin_registry registry({link_dir});
	const auto result = registry.load(kGoodPlugin);
	std::filesystem::remove_all(real_dir);
	std::filesystem::remove_all(link_dir);
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, datadog::plugin_error_code::untrusted_location);
	EXPECT_NE(result.error().message.find("symlink"), std::string::npos);
	EXPECT_EQ(registry.loaded_count(), 0U);
}

TEST(PluginRegistryTest, StickyWorldWritableDirectoryIsAllowed) {
	// /tmp-style directory (1777): group/other-writable but sticky, so only an entry's owner can
	// replace it — the loader accepts it.
	const auto dir = std::filesystem::temp_directory_path() / "datadog_test_sticky_dir";
	std::filesystem::remove_all(dir);
	std::filesystem::create_directories(dir);
	std::filesystem::copy_file(test_plugin_dir() / "libtest_plugin.so", dir / "libtest_plugin.so",
	                           std::filesystem::copy_options::overwrite_existing);
	std::filesystem::permissions(
	    dir,
	    std::filesystem::perms::owner_all | std::filesystem::perms::group_write |
	        std::filesystem::perms::others_write | std::filesystem::perms::sticky_bit,
	    std::filesystem::perm_options::replace);
	datadog::plugin_registry registry({dir});
	const auto handle = must_load(registry, kGoodPlugin);
	std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
	                             std::filesystem::perm_options::replace);
	std::filesystem::remove_all(dir);
	ASSERT_NE(handle, nullptr);
	EXPECT_EQ(handle->name, kGoodPlugin);
}

TEST(PluginRegistryTest, FirstSearchPathDirectoryWins) {
	const std::filesystem::path nowhere = test_plugin_dir() / "no_such_dir";
	datadog::plugin_registry registry({nowhere, test_plugin_dir()});
	const auto handle = must_load(registry, kGoodPlugin);
	ASSERT_NE(handle, nullptr);
	datadog::plugin_registry empty_registry({nowhere});
	const auto missing = empty_registry.load(kGoodPlugin);
	ASSERT_FALSE(missing.has_value());
	EXPECT_EQ(missing.error().code, datadog::plugin_error_code::not_found);
}

TEST(PluginRegistryTest, ReleaseOfUnknownPluginIsANoOp) {
	datadog::plugin_registry registry({test_plugin_dir()});
	registry.release("never_loaded");
	EXPECT_EQ(registry.loaded_count(), 0U);
}

TEST(PluginRegistryTest, CreateComponentThroughTheDescriptor) {
	datadog::plugin_registry registry({test_plugin_dir()});
	const auto handle = must_load(registry, kGoodPlugin);
	ASSERT_NE(handle, nullptr);
	boost::asio::io_context io_context;
	const datadog::create_params params{
	    .component_name = "test_plugin#0",
	    .params = {{"enabled", false}, {"count", std::int64_t{42}}},
	    .executor = io_context.get_executor(),
	};
	auto component = handle->create(params);
	ASSERT_NE(component, nullptr);
	EXPECT_EQ(component->component_name(), "test_plugin#0");
	EXPECT_EQ(component->plugin_name(), kGoodPlugin);
	const auto &ref = component->config();
	EXPECT_EQ(find_field(ref, "enabled").get(), datadog::config_value{false});
	EXPECT_EQ(find_field(ref, "count").get(), datadog::config_value{std::int64_t{42}});
	EXPECT_EQ(find_field(ref, "log_level").get(), datadog::config_value{std::string{"info"}});
	// run() is a coroutine: creating the awaitable does not start it (the manager co_spawns it on
	// the component's strand in phase 5); destroying it unstarted is a no-op.
	EXPECT_NO_THROW({
		const auto awaitable = component->run();
		(void)awaitable;
	});
}

TEST(PluginRegistryTest, CreateWithUnknownKeyThrows) {
	datadog::plugin_registry registry({test_plugin_dir()});
	const auto handle = must_load(registry, kGoodPlugin);
	ASSERT_NE(handle, nullptr);
	boost::asio::io_context io_context;
	const datadog::create_params params{
	    .component_name = "test_plugin#1",
	    .params = {{"no_such_key", true}},
	    .executor = io_context.get_executor(),
	};
	EXPECT_THROW(handle->create(params), std::invalid_argument);
}

namespace {

constexpr std::chrono::seconds kWaitTimeout{10};
constexpr int kTaskCount = 60;

// Deliberately not derived from std::exception: exercises the runner's catch-all path.
struct foreign_error {};

template <typename T> void expect_ready(std::future<T> &future) {
	ASSERT_EQ(future.wait_for(kWaitTimeout), std::future_status::ready);
}

// A running worker pool + control plane for the launch tests (doc 05); stopped in reverse
// order by the destructor.
class execution_fixture {
  public:
	execution_fixture() {
		pool_.start();
		control_.start();
	}
	~execution_fixture() {
		control_.stop();
		pool_.stop();
	}
	execution_fixture(const execution_fixture &) = delete;
	execution_fixture &operator=(const execution_fixture &) = delete;
	execution_fixture(execution_fixture &&) = delete;
	execution_fixture &operator=(execution_fixture &&) = delete;

	[[nodiscard]] datadog::worker_pool &pool() noexcept { return pool_; }
	[[nodiscard]] datadog::control_plane &control() noexcept { return control_; }

	[[nodiscard]] std::thread::id control_thread_id() const {
		std::promise<std::thread::id> probe;
		auto probe_future = probe.get_future();
		boost::asio::post(control_.strand(),
		                  [&probe] { probe.set_value(std::this_thread::get_id()); });
		expect_ready(probe_future);
		return probe_future.get();
	}

	// Launches comp on the given strand and returns a future completed with the coroutine's
	// exception (nullptr on a clean return).
	template <typename Component>
	[[nodiscard]] std::future<std::exception_ptr>
	launch(Component &comp, const boost::asio::any_io_executor &strand,
	       const std::shared_ptr<boost::asio::cancellation_signal> &stop_signal) const {
		const auto completed = std::make_shared<std::promise<std::exception_ptr>>();
		auto future = completed->get_future();
		datadog::launch_component(
		    {
		        .component_strand = strand,
		        .control_strand = control_.strand(),
		        .stop_signal = stop_signal,
		        .on_complete =
		            [completed](const std::exception_ptr &error) { completed->set_value(error); },
		    },
		    comp);
		return future;
	}

  private:
	datadog::worker_pool pool_{1};
	datadog::control_plane control_;
};

} // namespace

TEST(ExecutionModelTest, ResolveThreadCountDefaultsToCappedAuto) {
	const auto resolved = datadog::resolve_thread_count({});
	ASSERT_TRUE(resolved.has_value());
	EXPECT_GE(*resolved, 1U);
	EXPECT_LE(*resolved, datadog::kMaxAutoThreads);
}

TEST(ExecutionModelTest, ResolveThreadCountHonoursExplicitValue) {
	const datadog::config_params core{{"threads", std::int64_t{4}}};
	const auto resolved = datadog::resolve_thread_count(core);
	ASSERT_TRUE(resolved.has_value());
	EXPECT_EQ(*resolved, 4U);
}

TEST(ExecutionModelTest, ResolveThreadCountZeroMeansAuto) {
	const datadog::config_params core{{"threads", std::int64_t{0}}};
	const auto resolved = datadog::resolve_thread_count(core);
	ASSERT_TRUE(resolved.has_value());
	EXPECT_GE(*resolved, 1U);
	EXPECT_LE(*resolved, datadog::kMaxAutoThreads);
}

TEST(ExecutionModelTest, ResolveThreadCountRejectsBadValues) {
	const datadog::config_params negative{{"threads", std::int64_t{-1}}};
	EXPECT_FALSE(datadog::resolve_thread_count(negative).has_value());
	const datadog::config_params not_an_integer{{"threads", true}};
	const auto resolved = datadog::resolve_thread_count(not_an_integer);
	ASSERT_FALSE(resolved.has_value());
	EXPECT_NE(resolved.error().find("threads"), std::string::npos);
}

TEST(ExecutionModelTest, WorkerPoolRejectsZeroThreads) {
	EXPECT_THROW(datadog::worker_pool(0), std::invalid_argument);
}

TEST(ExecutionModelTest, WorkerPoolRunsExactlyItsThreadCount) {
	constexpr std::size_t kPoolSize = 3;
	datadog::worker_pool pool(kPoolSize);
	EXPECT_EQ(pool.thread_count(), kPoolSize);
	pool.start();
	std::mutex mutex;
	std::set<std::thread::id> thread_ids;
	std::atomic<int> done{0};
	std::promise<void> all_done;
	auto all_done_future = all_done.get_future();
	for (int task = 0; task < kTaskCount; ++task) {
		boost::asio::post(pool.next_strand(), [&] {
			{
				const std::scoped_lock lock(mutex);
				thread_ids.insert(std::this_thread::get_id());
			}
			if (done.fetch_add(1) + 1 == kTaskCount) {
				all_done.set_value();
			}
		});
	}
	expect_ready(all_done_future);
	// No thread explosion: kTaskCount tasks ran on exactly kPoolSize threads (doc 05).
	EXPECT_EQ(thread_ids.size(), kPoolSize);
	pool.stop();
}

TEST(ExecutionModelTest, StrandsAreAssignedRoundRobin) {
	constexpr std::size_t kPoolSize = 2;
	constexpr int kStrandCount = 6;
	datadog::worker_pool pool(kPoolSize);
	pool.start();
	std::mutex mutex;
	std::vector<std::thread::id> thread_of(static_cast<std::size_t>(kStrandCount));
	std::atomic<int> done{0};
	std::promise<void> all_done;
	auto all_done_future = all_done.get_future();
	for (int strand_index = 0; strand_index < kStrandCount; ++strand_index) {
		const auto strand = pool.next_strand();
		boost::asio::post(strand, [&, strand_index] {
			{
				const std::scoped_lock lock(mutex);
				thread_of.at(static_cast<std::size_t>(strand_index)) = std::this_thread::get_id();
			}
			if (done.fetch_add(1) + 1 == kStrandCount) {
				all_done.set_value();
			}
		});
	}
	expect_ready(all_done_future);
	// Round-robin over 2 io_contexts: even strands share one thread, odd strands the other.
	EXPECT_EQ(thread_of.at(0), thread_of.at(2));
	EXPECT_EQ(thread_of.at(0), thread_of.at(4));
	EXPECT_EQ(thread_of.at(1), thread_of.at(3));
	EXPECT_EQ(thread_of.at(1), thread_of.at(5));
	EXPECT_NE(thread_of.at(0), thread_of.at(1));
	pool.stop();
}

TEST(ExecutionModelTest, OneStrandSerializesItsHandlers) {
	datadog::worker_pool pool(2);
	pool.start();
	const auto strand = pool.next_strand();
	std::atomic<int> inside{0};
	std::atomic<int> max_inside{0};
	std::atomic<int> counter{0};
	std::promise<void> all_done;
	auto all_done_future = all_done.get_future();
	for (int task = 0; task < kTaskCount; ++task) {
		boost::asio::post(strand, [&] {
			const int now = inside.fetch_add(1) + 1;
			int observed_max = max_inside.load();
			while (now > observed_max && !max_inside.compare_exchange_weak(observed_max, now)) {
			}
			counter.fetch_add(1);
			inside.fetch_sub(1);
			if (counter.load() == kTaskCount) {
				all_done.set_value();
			}
		});
	}
	expect_ready(all_done_future);
	EXPECT_EQ(counter.load(), kTaskCount);
	EXPECT_EQ(max_inside.load(), 1); // never two handlers of the same strand at once
	pool.stop();
}

TEST(ExecutionModelTest, ControlPlaneDeliversSignalsOnItsStrand) {
	datadog::control_plane control;
	control.start();
	std::promise<std::thread::id> control_thread;
	auto control_thread_future = control_thread.get_future();
	boost::asio::post(control.strand(),
	                  [&] { control_thread.set_value(std::this_thread::get_id()); });
	expect_ready(control_thread_future);
	const auto control_thread_id = control_thread_future.get();

	std::promise<std::pair<int, std::thread::id>> received;
	auto received_future = received.get_future();
	boost::asio::post(control.strand(), [&] {
		control.signals().async_wait([&](const auto &error_code, int signal_number) {
			if (!error_code) {
				received.set_value({signal_number, std::this_thread::get_id()});
			}
		});
	});
	EXPECT_EQ(std::raise(SIGUSR1), 0);
	expect_ready(received_future);
	const auto [signal_number, handler_thread] = received_future.get();
	EXPECT_EQ(signal_number, SIGUSR1);
	// The async_wait handler ran on the control strand (doc 05).
	EXPECT_EQ(handler_thread, control_thread_id);
	control.stop();
}

TEST(ExecutionModelTest, LaunchCompletesOnTheControlStrand) {
	execution_fixture fixture;
	const auto control_thread_id = fixture.control_thread_id();
	mock_component comp("mock#0");
	std::promise<std::pair<std::exception_ptr, std::thread::id>> completed;
	auto completed_future = completed.get_future();
	datadog::launch_component(
	    {
	        .component_strand = fixture.pool().next_strand(),
	        .control_strand = fixture.control().strand(),
	        .stop_signal = std::make_shared<boost::asio::cancellation_signal>(),
	        .on_complete =
	            [&](const std::exception_ptr &error) {
		            completed.set_value({error, std::this_thread::get_id()});
	            },
	    },
	    comp);
	expect_ready(completed_future);
	const auto [error, completion_thread] = completed_future.get();
	EXPECT_EQ(error, nullptr); // clean return
	EXPECT_EQ(completion_thread, control_thread_id);
}

TEST(ExecutionModelTest, PostedStopCancelsTheComponentCoroutine) {
	execution_fixture fixture;
	const auto strand = fixture.pool().next_strand();
	cancellable_component comp("cancel#0", strand);
	const auto stop_signal = std::make_shared<boost::asio::cancellation_signal>();
	auto completed_future = fixture.launch(comp, strand, stop_signal);
	// Stopping = posting the emission of the stop signal onto the component's own strand.
	datadog::post_component_stop(strand, stop_signal);
	expect_ready(completed_future);
	EXPECT_EQ(completed_future.get(), nullptr); // the component caught the cancellation
	EXPECT_TRUE(comp.cancellation_observed());
}

TEST(ExecutionModelTest, ThrowingRunReportsTheExceptionToTheCompletion) {
	execution_fixture fixture;
	const auto strand = fixture.pool().next_strand();
	throwing_component comp("boom#0", strand);
	const auto stop_signal = std::make_shared<boost::asio::cancellation_signal>();
	auto completed_future = fixture.launch(comp, strand, stop_signal);
	expect_ready(completed_future);
	const auto error = completed_future.get();
	ASSERT_NE(error, nullptr);
	EXPECT_THROW(std::rethrow_exception(error), std::runtime_error);
}

TEST(ExecutionModelTest, CompletionBroadcastsToEveryRegisteredWaiter) {
	// The waiter pattern of doc 06: persistent stop state plus a waiter list invoked all at
	// once on the control strand when the completion arrives.
	struct stop_state {
		bool stopped = false;
		std::vector<std::function<void()>> waiters;
	};
	constexpr int kWaiterCount = 3;
	execution_fixture fixture;
	const auto stop = std::make_shared<stop_state>();
	std::atomic<int> woken{0};
	std::promise<void> all_woken;
	auto all_woken_future = all_woken.get_future();
	for (int waiter_index = 0; waiter_index < kWaiterCount; ++waiter_index) {
		stop->waiters.emplace_back([&] {
			if (woken.fetch_add(1) + 1 == kWaiterCount) {
				all_woken.set_value();
			}
		});
	}
	mock_component comp("broadcast#0");
	datadog::launch_component(
	    {
	        .component_strand = fixture.pool().next_strand(),
	        .control_strand = fixture.control().strand(),
	        .stop_signal = std::make_shared<boost::asio::cancellation_signal>(),
	        .on_complete =
	            [stop](const std::exception_ptr &) {
		            stop->stopped = true;
		            for (const auto &waiter : std::exchange(stop->waiters, {})) {
			            waiter();
		            }
	            },
	    },
	    comp);
	expect_ready(all_woken_future);
	EXPECT_EQ(woken.load(), kWaiterCount);
	EXPECT_TRUE(stop->stopped);
	EXPECT_TRUE(stop->waiters.empty());
}

TEST(ExecutionModelTest, WorkerThreadSurvivesAHandlerException) {
	datadog::worker_pool pool(1);
	pool.start();
	const auto strand = pool.next_strand();
	std::promise<void> threw;
	auto threw_future = threw.get_future();
	boost::asio::post(strand, [&] {
		threw.set_value();
		throw std::runtime_error("handler boom");
	});
	expect_ready(threw_future);
	// Even a non-std::exception must not kill the worker: the catch-all re-enters run().
	std::promise<void> threw_unknown;
	auto threw_unknown_future = threw_unknown.get_future();
	boost::asio::post(strand, [&] {
		threw_unknown.set_value();
		// NOLINTNEXTLINE(bugprone-std-exception-baseclass,hicpp-exception-baseclass)
		throw foreign_error{};
	});
	expect_ready(threw_unknown_future);
	// The worker re-entered run(): a later handler still runs on it (doc 05).
	std::promise<void> after;
	auto after_future = after.get_future();
	boost::asio::post(strand, [&] { after.set_value(); });
	expect_ready(after_future);
	pool.stop();
}

TEST(ExecutionModelTest, ControlStopFromItsOwnThreadIsSafe) {
	datadog::control_plane control;
	control.start();
	std::promise<void> stopped;
	auto stopped_future = stopped.get_future();
	boost::asio::post(control.strand(), [&] {
		control.stop(); // self-join would throw std::system_error — only requests the stop here
		stopped.set_value();
	});
	expect_ready(stopped_future);
	control.stop(); // from this thread: joins the now-finished control thread
}

namespace {

constexpr int kPollAttempts = 200;
constexpr std::chrono::milliseconds kPollInterval{5};
constexpr std::int64_t kStayCountFive = 5;
constexpr std::int64_t kStayCountSeven = 7;
constexpr std::int64_t kStayCountNine = 9;
constexpr std::int64_t kStayCountFortyThree = 43;
constexpr std::size_t kOnePlugin = 1;
constexpr std::size_t kTwoPlugins = 2;
constexpr std::size_t kThreeComponents = 3;

// The coroutine body of run_on_control as a plain function: a capturing lambda coroutine
// would trip cppcoreguidelines-avoid-capturing-lambda-coroutines.
template <typename T>
boost::asio::awaitable<void> run_op_coro(std::shared_ptr<std::promise<T>> promise,
                                         std::function<boost::asio::awaitable<T>()> operation) {
	if constexpr (std::is_void_v<T>) {
		co_await operation();
		promise->set_value();
	} else {
		promise->set_value(co_await operation());
	}
}

// Runs operation() (a callable returning an awaitable) on the control strand; the returned
// future completes with the operation's result, or with the exception that escaped it.
template <typename T>
std::future<T> run_on_control(datadog::control_plane &control,
                              std::function<boost::asio::awaitable<T>()> operation) {
	const auto promise = std::make_shared<std::promise<T>>();
	auto future = promise->get_future();
	// NOLINTNEXTLINE(misc-include-cleaner) — co_spawn is macro-declared, unmappable to its header
	boost::asio::co_spawn(control.strand(), run_op_coro<T>(promise, std::move(operation)),
	                      [promise](const std::exception_ptr &error) mutable {
		                      if (error != nullptr) {
			                      promise->set_exception(error);
		                      }
	                      });
	return future;
}

// The coroutine body of manager_fixture::query_value, as a plain function (same reason).
template <typename T> boost::asio::awaitable<T> query_coro(std::function<T()> query_fn) {
	co_return query_fn();
}

// A running worker pool + control plane + component_manager over the test plugin directory
// (doc 06). The destructor stops every remaining component before stopping the executors.
class manager_fixture {
  public:
	manager_fixture()
	    : manager_([this] { return pool_.next_strand(); }, control_.strand(), {test_plugin_dir()}) {
		pool_.start();
		control_.start();
	}
	~manager_fixture() {
		try {
			auto stopped = run<void>([this] { return manager_.stop_all(); });
			if (stopped.wait_for(kWaitTimeout) == std::future_status::ready) {
				stopped.get();
			}
			control_.stop();
			pool_.stop();
		} catch (...) {
			ADD_FAILURE() << "manager_fixture teardown threw";
		}
	}
	manager_fixture(const manager_fixture &) = delete;
	manager_fixture &operator=(const manager_fixture &) = delete;
	manager_fixture(manager_fixture &&) = delete;
	manager_fixture &operator=(manager_fixture &&) = delete;

	[[nodiscard]] datadog::component_manager &manager() noexcept { return manager_; }

	// Runs a manager lifecycle operation (an awaitable) on the control strand.
	template <typename T>
	[[nodiscard]] std::future<T> run(std::function<boost::asio::awaitable<T>()> operation) {
		return run_on_control<T>(control_, std::move(operation));
	}

	// Runs a read-only manager query on the control strand and waits for it.
	template <typename T> [[nodiscard]] T query_value(std::function<T()> query_fn) {
		auto future =
		    run<T>([query_fn = std::move(query_fn)] { return query_coro<T>(std::move(query_fn)); });
		expect_ready(future);
		return future.get();
	}

	[[nodiscard]] std::vector<datadog::component_info> list() {
		return query_value<std::vector<datadog::component_info>>(
		    [this] { return manager_.list(); });
	}
	[[nodiscard]] std::size_t component_count() {
		return query_value<std::size_t>([this] { return manager_.component_count(); });
	}
	[[nodiscard]] std::size_t loaded_plugin_count() {
		return query_value<std::size_t>([this] { return manager_.loaded_plugin_count(); });
	}
	[[nodiscard]] std::expected<boost::json::value, datadog::manager_error>
	dump(std::optional<std::string_view> component_name) {
		return query_value<std::expected<boost::json::value, datadog::manager_error>>(
		    [this, component_name] { return manager_.dump(component_name); });
	}
	[[nodiscard]] std::expected<datadog::config_value, datadog::manager_error>
	get_param(const datadog::param_address &target) {
		return query_value<std::expected<datadog::config_value, datadog::manager_error>>(
		    [this, target] { return manager_.get_param(target); });
	}
	[[nodiscard]] std::expected<datadog::config_schema, datadog::manager_error>
	schema(std::string_view plugin) {
		return query_value<std::expected<datadog::config_schema, datadog::manager_error>>(
		    [this, plugin] { return manager_.schema(plugin); });
	}

	// Polls list() on the control strand until the component reaches the expected state.
	[[nodiscard]] bool wait_for_state(std::string_view name, datadog::component_state state) {
		for (int attempt = 0; attempt < kPollAttempts; ++attempt) {
			for (const auto &info : list()) {
				if (info.component_name == name && info.state == state) {
					return true;
				}
			}
			std::this_thread::sleep_for(kPollInterval);
		}
		return false;
	}

  private:
	datadog::worker_pool pool_{1};
	datadog::control_plane control_;
	datadog::component_manager manager_;
};

datadog::config_section make_section(std::string plugin, std::string component_name,
                                     datadog::config_params params) {
	return {
	    .plugin = std::move(plugin),
	    .component_name = std::move(component_name),
	    .params = std::move(params),
	};
}

datadog::config_tree tree_with(datadog::config_section section) {
	datadog::config_tree tree;
	tree.sections = {
	    std::move(section),
	};
	return tree;
}

// Runs an operation on the fixture's control strand and returns its result.
template <typename T>
T run_op(manager_fixture &fixture, std::function<boost::asio::awaitable<T>()> operation) {
	auto future = fixture.run<T>(std::move(operation));
	expect_ready(future);
	return future.get();
}

datadog::reconcile_report reconcile(manager_fixture &fixture, datadog::config_tree tree) {
	return run_op<datadog::reconcile_report>(fixture, [&fixture, tree = std::move(tree)] mutable {
		return fixture.manager().reconcile(std::move(tree));
	});
}

std::expected<void, datadog::manager_error> unload(manager_fixture &fixture,
                                                   std::string component_name) {
	return run_op<std::expected<void, datadog::manager_error>>(
	    fixture, [&fixture, component_name = std::move(component_name)] mutable {
		    return fixture.manager().unload_component(std::move(component_name));
	    });
}

std::expected<void, datadog::manager_error>
set_param(manager_fixture &fixture, datadog::param_address target, std::string value) {
	return run_op<std::expected<void, datadog::manager_error>>(
	    fixture, [&fixture, target = std::move(target), value = std::move(value)] mutable {
		    return fixture.manager().set_param(std::move(target), std::move(value));
	    });
}

std::expected<std::string, datadog::manager_error>
load_component(manager_fixture &fixture, std::string plugin, datadog::config_params params,
               std::optional<std::string> explicit_name) {
	return run_op<std::expected<std::string, datadog::manager_error>>(
	    fixture, [plugin = std::move(plugin), params = std::move(params),
	              explicit_name = std::move(explicit_name), &fixture] mutable {
		    return fixture.manager().load_component(std::move(plugin), std::move(params),
		                                            std::move(explicit_name));
	    });
}

std::expected<datadog::reconcile_report, datadog::config_error>
load_config_file(manager_fixture &fixture, const std::filesystem::path &config_path) {
	return run_op<std::expected<datadog::reconcile_report, datadog::config_error>>(
	    fixture,
	    [&fixture, &config_path] { return fixture.manager().load_config_file(config_path); });
}

void write_text_file(const std::filesystem::path &path, std::string_view text) {
	std::ofstream out(path);
	out << text;
}

void expect_created(const datadog::reconcile_report &report,
                    const std::vector<std::string> &names) {
	EXPECT_EQ(report.created, names);
	EXPECT_TRUE(report.errors.empty());
}

// Finds one component in a list() result and checks it against the expected row.
void expect_listed(const std::vector<datadog::component_info> &listed,
                   const datadog::component_info &expected) {
	const auto found = std::ranges::find_if(listed, [&expected](const auto &info) {
		return info.component_name == expected.component_name;
	});
	ASSERT_NE(found, listed.end()) << "component not listed: " << expected.component_name;
	EXPECT_EQ(found->plugin_name, expected.plugin_name);
	EXPECT_EQ(found->state, expected.state);
}

void expect_invalid_plugin_name_rejected(manager_fixture &fixture, const std::string &name) {
	const auto loaded = load_component(fixture, name, {}, std::nullopt);
	ASSERT_FALSE(loaded.has_value());
	EXPECT_EQ(loaded.error().code, datadog::manager_error_code::unknown_plugin);
	EXPECT_NE(loaded.error().message.find("invalid plugin name"), std::string::npos);
	const auto schema = fixture.schema(name);
	ASSERT_FALSE(schema.has_value());
	EXPECT_EQ(schema.error().code, datadog::manager_error_code::unknown_plugin);
}

} // namespace

TEST(ComponentManagerTest, ReconcileCreatesComponentsAndLoadsPluginsOnDemand) {
	manager_fixture fixture;
	datadog::config_tree tree;
	tree.sections = {
	    make_section("test_plugin_stay", "stay#0", {{"count", kStayCountFive}}),
	    make_section("test_plugin_stay", "stay#1", {}),
	    make_section("test_plugin", "instant#0", {}),
	};
	const auto report = reconcile(fixture, std::move(tree));
	expect_created(report, {"stay#0", "stay#1", "instant#0"});
	EXPECT_EQ(fixture.component_count(), kThreeComponents);
	// The two stay components share one dlopen of test_plugin_stay (doc 02).
	EXPECT_EQ(fixture.loaded_plugin_count(), kTwoPlugins);
	// test_plugin's run() returns immediately: its completion is broadcast on the control strand.
	EXPECT_TRUE(fixture.wait_for_state("instant#0", datadog::component_state::stopped));
	const auto listed = fixture.list();
	ASSERT_EQ(listed.size(), kThreeComponents);
	expect_listed(listed, {
	                          .component_name = "stay#0",
	                          .plugin_name = "test_plugin_stay",
	                          .state = datadog::component_state::running,
	                      });
	expect_listed(listed, {
	                          .component_name = "stay#1",
	                          .plugin_name = "test_plugin_stay",
	                          .state = datadog::component_state::running,
	                      });
	expect_listed(listed, {
	                          .component_name = "instant#0",
	                          .plugin_name = "test_plugin",
	                          .state = datadog::component_state::stopped,
	                      });
	// The typed params reached the component's live config (doc 03).
	const auto stay_dump = fixture.dump("stay#0");
	ASSERT_TRUE(stay_dump.has_value());
	EXPECT_EQ(stay_dump->at("count").as_int64(), kStayCountFive);
}

TEST(ComponentManagerTest, ReconcileUpdateAppliesParamsHotWithoutRestart) {
	manager_fixture fixture;
	expect_created(reconcile(fixture, tree_with(make_section("test_plugin_stay", "stay#0",
	                                                         {{"count", kStayCountFive}}))),
	               {"stay#0"});
	const auto report = reconcile(
	    fixture,
	    tree_with(make_section("test_plugin_stay", "stay#0", {{"count", kStayCountFortyThree}})));
	EXPECT_TRUE(report.created.empty());
	EXPECT_TRUE(report.removed.empty());
	EXPECT_EQ(report.updated, std::vector<std::string>{"stay#0"});
	EXPECT_TRUE(report.errors.empty());
	// Hot update: same live component, new value visible, still running, plugin not reloaded.
	const auto stay_dump = fixture.dump("stay#0");
	ASSERT_TRUE(stay_dump.has_value());
	EXPECT_EQ(stay_dump->at("count").as_int64(), kStayCountFortyThree);
	const auto listed = fixture.list();
	ASSERT_EQ(listed.size(), kOnePlugin);
	expect_listed(listed, {
	                          .component_name = "stay#0",
	                          .plugin_name = "test_plugin_stay",
	                          .state = datadog::component_state::running,
	                      });
	EXPECT_EQ(fixture.loaded_plugin_count(), kOnePlugin);
}

TEST(ComponentManagerTest, ReconcileRemovesComponentsAndReleasesLastPlugin) {
	manager_fixture fixture;
	datadog::config_tree both;
	both.sections = {
	    make_section("test_plugin_stay", "stay#0", {}),
	    make_section("test_plugin_stay", "stay#1", {}),
	};
	expect_created(reconcile(fixture, std::move(both)), {"stay#0", "stay#1"});
	EXPECT_EQ(fixture.loaded_plugin_count(), kOnePlugin);

	const auto second = reconcile(fixture, tree_with(make_section("test_plugin_stay", "stay#0",
	                                                              {{"count", kStayCountNine}})));
	EXPECT_EQ(second.removed, std::vector<std::string>{"stay#1"});
	EXPECT_TRUE(second.errors.empty());
	EXPECT_EQ(fixture.component_count(), kOnePlugin);
	// stay#0 still uses the plugin: no dlclose yet (doc 02).
	EXPECT_EQ(fixture.loaded_plugin_count(), kOnePlugin);

	const auto third = reconcile(fixture, datadog::config_tree{});
	EXPECT_EQ(third.removed, std::vector<std::string>{"stay#0"});
	EXPECT_EQ(fixture.component_count(), 0U);
	// Last component of the plugin destroyed: the library is released (doc 02, doc 06).
	EXPECT_EQ(fixture.loaded_plugin_count(), 0U);
}

TEST(ComponentManagerTest, LoadConfigFileParseErrorIsAtomic) {
	manager_fixture fixture;
	const auto unique_suffix =
	    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
	const auto config_path =
	    std::filesystem::temp_directory_path() / ("datadog-mgr-test-" + unique_suffix + ".conf");
	write_text_file(config_path, "[test_plugin_stay]\nname: stay-file\ncount: 7\n");
	const auto first = load_config_file(fixture, config_path);
	ASSERT_TRUE(first.has_value());
	ASSERT_EQ(first->created.size(), 1U);
	EXPECT_EQ(first->created.front(), "stay-file");
	EXPECT_EQ(fixture.component_count(), 1U);

	// A malformed file: the parse error is reported and nothing changes (doc 06).
	write_text_file(config_path, "[test_plugin_stay\ncount: x\n");
	const auto second = load_config_file(fixture, config_path);
	ASSERT_FALSE(second.has_value());
	EXPECT_GE(second.error().line, 1U);
	EXPECT_EQ(fixture.component_count(), 1U);
	const auto running_dump = fixture.dump("stay-file");
	ASSERT_TRUE(running_dump.has_value());
	EXPECT_EQ(running_dump->at("count").as_int64(), kStayCountSeven); // old config keeps running
	expect_listed(fixture.list(), {
	                                  .component_name = "stay-file",
	                                  .plugin_name = "test_plugin_stay",
	                                  .state = datadog::component_state::running,
	                              });
	std::filesystem::remove(config_path);
}

TEST(ComponentManagerTest, OverlappingOperationsSerializeThroughTheFifoQueue) {
	manager_fixture fixture;
	expect_created(reconcile(fixture, tree_with(make_section("test_plugin_stay", "stay#0", {}))),
	               {"stay#0"});
	// Posted back-to-back: unload holds the gate during its asynchronous stop wait, so set_param
	// must run only after the unload has fully finished (doc 06 FIFO queue) — and then finds the
	// component gone.
	auto unload_future = fixture.run<std::expected<void, datadog::manager_error>>(
	    [&fixture] { return fixture.manager().unload_component("stay#0"); });
	auto set_future = fixture.run<std::expected<void, datadog::manager_error>>([&fixture] {
		return fixture.manager().set_param({.component = "stay#0", .key = "count"}, "42");
	});
	expect_ready(unload_future);
	expect_ready(set_future);
	EXPECT_TRUE(unload_future.get().has_value());
	const auto set_result = set_future.get();
	ASSERT_FALSE(set_result.has_value());
	EXPECT_EQ(set_result.error().code, datadog::manager_error_code::unknown_component);
	EXPECT_EQ(fixture.component_count(), 0U);
	EXPECT_EQ(fixture.loaded_plugin_count(), 0U);
}

TEST(ComponentManagerTest, UnloadOfSpontaneouslyStoppedComponentClaimsRemovalImmediately) {
	manager_fixture fixture;
	expect_created(reconcile(fixture, tree_with(make_section("test_plugin", "instant#0", {}))),
	               {"instant#0"});
	// run() returned on its own: the completion was already broadcast (doc 06 branch 3).
	EXPECT_TRUE(fixture.wait_for_state("instant#0", datadog::component_state::stopped));
	EXPECT_TRUE(unload(fixture, "instant#0").has_value());
	EXPECT_EQ(fixture.component_count(), 0U);
	EXPECT_EQ(fixture.loaded_plugin_count(), 0U);
}

TEST(ComponentManagerTest, DoubleUnloadReturnsUnknownComponent) {
	manager_fixture fixture;
	expect_created(reconcile(fixture, tree_with(make_section("test_plugin_stay", "stay#0", {}))),
	               {"stay#0"});
	EXPECT_TRUE(unload(fixture, "stay#0").has_value());
	const auto second = unload(fixture, "stay#0");
	ASSERT_FALSE(second.has_value());
	EXPECT_EQ(second.error().code, datadog::manager_error_code::unknown_component);
	EXPECT_EQ(fixture.component_count(), 0U);
}

TEST(ComponentManagerTest, SetParamAppliesValuesHot) {
	manager_fixture fixture;
	expect_created(reconcile(fixture, tree_with(make_section("test_plugin_stay", "stay#0", {}))),
	               {"stay#0"});
	EXPECT_TRUE(set_param(fixture, {.component = "stay#0", .key = "count"}, "43").has_value());
	const auto count = fixture.get_param({.component = "stay#0", .key = "count"});
	ASSERT_TRUE(count.has_value());
	EXPECT_EQ(std::get<std::int64_t>(*count), kStayCountFortyThree);
	// The common base-class field is hot-changeable too (common_config::log_level, doc 03).
	EXPECT_TRUE(
	    set_param(fixture, {.component = "stay#0", .key = "log_level"}, "debug").has_value());
	const auto level = fixture.get_param({.component = "stay#0", .key = "log_level"});
	ASSERT_TRUE(level.has_value());
	EXPECT_EQ(std::get<std::string>(*level), "debug");
}

TEST(ComponentManagerTest, SetParamValidatesErrors) {
	manager_fixture fixture;
	expect_created(reconcile(fixture, tree_with(make_section("test_plugin_stay", "stay#0", {}))),
	               {"stay#0"});
	// "not-a-number" parses as a string, which does not convert to int64 (doc 03).
	const auto bad = set_param(fixture, {.component = "stay#0", .key = "count"}, "not-a-number");
	ASSERT_FALSE(bad.has_value());
	EXPECT_EQ(bad.error().code, datadog::manager_error_code::invalid_value);
	// The failed set left the previous value in place.
	const auto count = fixture.get_param({.component = "stay#0", .key = "count"});
	ASSERT_TRUE(count.has_value());
	EXPECT_EQ(std::get<std::int64_t>(*count), 1); // schema default
	EXPECT_EQ(set_param(fixture, {.component = "stay#0", .key = "no_such_key"}, "1").error().code,
	          datadog::manager_error_code::unknown_key);
	EXPECT_EQ(set_param(fixture, {.component = "ghost#0", .key = "count"}, "1").error().code,
	          datadog::manager_error_code::unknown_component);
	EXPECT_EQ(fixture.get_param({.component = "ghost#0", .key = "count"}).error().code,
	          datadog::manager_error_code::unknown_component);
	EXPECT_EQ(fixture.get_param({.component = "stay#0", .key = "no_such_key"}).error().code,
	          datadog::manager_error_code::unknown_key);
}

TEST(ComponentManagerTest, LoadComponentDerivesNames) {
	manager_fixture fixture;
	const auto first = load_component(fixture, "test_plugin_stay", {}, std::nullopt);
	ASSERT_TRUE(first.has_value());
	EXPECT_EQ(*first, "test_plugin_stay#0");
	const auto second = load_component(fixture, "test_plugin_stay", {}, std::nullopt);
	ASSERT_TRUE(second.has_value());
	EXPECT_EQ(*second, "test_plugin_stay#1");
	const auto named = load_component(fixture, "test_plugin_stay", {}, std::string("custom"));
	ASSERT_TRUE(named.has_value());
	EXPECT_EQ(*named, "custom");
	const auto duplicate = load_component(fixture, "test_plugin_stay", {}, std::string("custom"));
	ASSERT_FALSE(duplicate.has_value());
	EXPECT_EQ(duplicate.error().code, datadog::manager_error_code::duplicate_component);
	const auto bad_plugin = load_component(fixture, "no_such_plugin", {}, std::nullopt);
	ASSERT_FALSE(bad_plugin.has_value());
	EXPECT_EQ(bad_plugin.error().code, datadog::manager_error_code::unknown_plugin);
	EXPECT_EQ(fixture.component_count(), kThreeComponents);
}

TEST(ComponentManagerTest, InvalidPluginNamesAreRejectedBeforeAnyLoad) {
	manager_fixture fixture;
	// Path-traversal names are rejected by the allowlist charset (doc 02, CWE-829) before any
	// filesystem probe; nothing is loaded.
	for (const auto &name : {std::string("../evil"), std::string("a/b"), std::string("")}) {
		expect_invalid_plugin_name_rejected(fixture, name);
	}
	EXPECT_EQ(fixture.loaded_plugin_count(), 0U);
}

TEST(ComponentManagerTest, SchemaLoadsThePluginOnDemand) {
	manager_fixture fixture;
	const auto schema = fixture.schema("test_plugin");
	ASSERT_TRUE(schema.has_value());
	ASSERT_EQ(schema->fields.size(), kThreeComponents); // log_level (base) + enabled + count
	EXPECT_EQ(schema->fields.at(0).name, "log_level");
	const auto bad_schema = fixture.schema("no_such_plugin");
	ASSERT_FALSE(bad_schema.has_value());
	EXPECT_EQ(bad_schema.error().code, datadog::manager_error_code::unknown_plugin);
}

TEST(ComponentManagerTest, ReconcileRecreatesComponentWhenPluginChanges) {
	manager_fixture fixture;
	expect_created(reconcile(fixture, tree_with(make_section("test_plugin_stay", "x", {}))), {"x"});
	const auto report = reconcile(fixture, tree_with(make_section("test_plugin", "x", {})));
	EXPECT_EQ(report.created, std::vector<std::string>{"x"});
	EXPECT_TRUE(report.errors.empty());
	// test_plugin's run() returns immediately: wait for its broadcast completion first.
	EXPECT_TRUE(fixture.wait_for_state("x", datadog::component_state::stopped));
	const auto listed = fixture.list();
	ASSERT_EQ(listed.size(), 1U);
	expect_listed(listed, {
	                          .component_name = "x",
	                          .plugin_name = "test_plugin",
	                          .state = datadog::component_state::stopped,
	                      });
	// test_plugin_stay was released (its last component destroyed), test_plugin loaded.
	EXPECT_EQ(fixture.loaded_plugin_count(), kOnePlugin);
}

TEST(ComponentManagerTest, ReconcileUpdateIsAtomicPerComponent) {
	manager_fixture fixture;
	expect_created(reconcile(fixture, tree_with(make_section("test_plugin_stay", "stay#0",
	                                                         {{"count", kStayCountFive}}))),
	               {"stay#0"});
	// One valid key + one unknown key: nothing is applied, the component is not reported as
	// updated, and the error names the component (doc 06).
	const auto report = reconcile(
	    fixture, tree_with(make_section("test_plugin_stay", "stay#0",
	                                    {{"count", kStayCountNine}, {"no_such_key", true}})));
	EXPECT_TRUE(report.updated.empty());
	ASSERT_EQ(report.errors.size(), 1U);
	EXPECT_EQ(report.errors.front().component_name, "stay#0");
	const auto stay_dump = fixture.dump("stay#0");
	ASSERT_TRUE(stay_dump.has_value());
	EXPECT_EQ(stay_dump->at("count").as_int64(), kStayCountFive); // unchanged
	// Same with a type mismatch on count plus a valid log_level change: all-or-nothing.
	const auto report2 =
	    reconcile(fixture, tree_with(make_section("test_plugin_stay", "stay#0",
	                                              {
	                                                  {"log_level", std::string("debug")},
	                                                  {"count", std::string("not-an-int")},
	                                              })));
	EXPECT_TRUE(report2.updated.empty());
	ASSERT_EQ(report2.errors.size(), 1U);
	const auto dump2 = fixture.dump("stay#0");
	ASSERT_TRUE(dump2.has_value());
	EXPECT_EQ(dump2->at("count").as_int64(), kStayCountFive); // unchanged
	EXPECT_EQ(dump2->at("log_level").as_string(), "info");    // unchanged
}

TEST(ComponentManagerTest, ReconcileUpdateRestoresSchemaDefaultsForRemovedKeys) {
	manager_fixture fixture;
	expect_created(reconcile(fixture, tree_with(make_section("test_plugin_stay", "stay#0",
	                                                         {{"count", kStayCountSeven}}))),
	               {"stay#0"});
	// Reload without `count`: the key falls back to its schema default (doc 03), so a reload
	// converges to the same configuration as a fresh load of the same file.
	const auto report =
	    reconcile(fixture, tree_with(make_section("test_plugin_stay", "stay#0", {})));
	EXPECT_TRUE(report.errors.empty());
	EXPECT_EQ(report.updated, std::vector<std::string>{"stay#0"}); // changed: 7 -> default 1
	const auto dump = fixture.dump("stay#0");
	ASSERT_TRUE(dump.has_value());
	EXPECT_EQ(dump->at("count").as_int64(), 1); // schema default of stay_config::count
	// Reloading the identical section again changes nothing and is not reported as updated.
	const auto again =
	    reconcile(fixture, tree_with(make_section("test_plugin_stay", "stay#0", {})));
	EXPECT_TRUE(again.updated.empty());
	EXPECT_TRUE(again.errors.empty());
}

TEST(ComponentManagerTest, ReconcileKeepsOldComponentWhenReplacementFails) {
	manager_fixture fixture;
	expect_created(reconcile(fixture, tree_with(make_section("test_plugin_stay", "x", {}))), {"x"});
	// Same component name, different plugin that does not exist: the replacement is built and
	// fails BEFORE the old entry is removed, so the old component keeps running (doc 06).
	const auto report = reconcile(fixture, tree_with(make_section("no_such_plugin", "x", {})));
	EXPECT_TRUE(report.created.empty());
	ASSERT_EQ(report.errors.size(), 1U);
	EXPECT_EQ(report.errors.front().component_name, "x");
	const auto listed = fixture.list();
	ASSERT_EQ(listed.size(), 1U);
	expect_listed(listed, {
	                          .component_name = "x",
	                          .plugin_name = "test_plugin_stay",
	                          .state = datadog::component_state::running,
	                      });
}

TEST(ComponentManagerTest, FailedCreationReleasesThePlugin) {
	manager_fixture fixture;
	// count as a string is rejected by the plugin factory: invalid_config, and the plugin
	// loaded for the attempt is released again because no live component uses it (doc 02).
	const auto result = load_component(fixture, "test_plugin_stay",
	                                   {{"count", std::string("not-an-int")}}, std::nullopt);
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, datadog::manager_error_code::invalid_config);
	EXPECT_EQ(fixture.loaded_plugin_count(), 0U);
}

TEST(ComponentManagerTest, AutomaticNamesProbeForAFreeOccurrence) {
	manager_fixture fixture;
	const auto first = load_component(fixture, "test_plugin_stay", {}, std::nullopt);
	ASSERT_TRUE(first.has_value());
	EXPECT_EQ(*first, "test_plugin_stay#0");
	const auto second = load_component(fixture, "test_plugin_stay", {}, std::nullopt);
	ASSERT_TRUE(second.has_value());
	EXPECT_EQ(*second, "test_plugin_stay#1");
	// Punch a hole: unload #0 while #1 stays. The next automatic name must probe for a free
	// occurrence instead of colliding with the still-live #1.
	ASSERT_TRUE(unload(fixture, "test_plugin_stay#0").has_value());
	const auto third = load_component(fixture, "test_plugin_stay", {}, std::nullopt);
	ASSERT_TRUE(third.has_value());
	EXPECT_EQ(*third, "test_plugin_stay#0");
	EXPECT_EQ(fixture.component_count(), 2U);
}

TEST(ComponentManagerTest, LoadConfigFileReadErrorIsReportedNotThrown) {
	manager_fixture fixture;
	// A directory opens as an ifstream but throws from the file buffer on read (libstdc++):
	// the failure must come back as a config_error, never escape the expected.
	const auto result = load_config_file(fixture, std::filesystem::temp_directory_path());
	ASSERT_FALSE(result.has_value());
	EXPECT_NE(result.error().message.find("cannot read"), std::string::npos);
	EXPECT_EQ(fixture.component_count(), 0U);
}

TEST(ComponentManagerTest, StopAllStopsEverythingAndReleasesPlugins) {
	manager_fixture fixture;
	datadog::config_tree tree;
	tree.sections = {
	    make_section("test_plugin_stay", "stay#0", {}),
	    make_section("test_plugin", "instant#0", {}),
	};
	expect_created(reconcile(fixture, std::move(tree)), {"stay#0", "instant#0"});
	EXPECT_EQ(fixture.component_count(), kTwoPlugins);
	EXPECT_EQ(fixture.loaded_plugin_count(), kTwoPlugins);
	run_op<void>(fixture, [&fixture] { return fixture.manager().stop_all(); });
	EXPECT_TRUE(fixture.list().empty());
	EXPECT_EQ(fixture.component_count(), 0U);
	EXPECT_EQ(fixture.loaded_plugin_count(), 0U);
}

// ---------------------------------------------------------------------------
// IPC control plane (doc 07): protocol (de)serialization, peer credentials, and the end-to-end
// server tests over a temporary Unix socket.
// ---------------------------------------------------------------------------

namespace {

// A fresh temporary directory per fixture, removed at teardown.
std::filesystem::path temp_dir_for(const std::string &label) {
	static std::atomic<int> counter{0};
	auto dir = std::filesystem::temp_directory_path() /
	           ("datadog-ipc-test-" + std::to_string(::getpid()) + "-" + label + "-" +
	            std::to_string(counter.fetch_add(1, std::memory_order_relaxed)));
	std::filesystem::create_directories(dir);
	return dir;
}

// A running worker pool + control plane + component_manager + ipc_server over a temporary Unix
// socket (doc 07). The server is NOT started by the constructor; tests call start_server() so
// they can install logging first when they need to capture audit lines.
class ipc_fixture {
  public:
	ipc_fixture()
	    : dir_(temp_dir_for("server")), socket_path_(dir_ / "control.sock"),
	      config_path_(dir_ / "datadog.conf"),
	      manager_([this] { return pool_.next_strand(); }, control_.strand(), {test_plugin_dir()}),
	      server_(control_.strand(), pool_.next_strand(), manager_, socket_path_, config_path_,
	              [this] { shutdown_callback_called_.store(true, std::memory_order_release); }) {
		pool_.start();
		control_.start();
	}
	~ipc_fixture() {
		try {
			auto stopped = run<void>([this] { return manager_.stop_all(); });
			if (stopped.wait_for(kWaitTimeout) == std::future_status::ready) {
				stopped.get();
			}
			control_.stop();
			pool_.stop();
		} catch (...) {
			ADD_FAILURE() << "ipc_fixture teardown threw";
		}
		std::error_code error;
		std::filesystem::remove_all(dir_, error);
	}
	ipc_fixture(const ipc_fixture &) = delete;
	ipc_fixture &operator=(const ipc_fixture &) = delete;
	ipc_fixture(ipc_fixture &&) = delete;
	ipc_fixture &operator=(ipc_fixture &&) = delete;

	[[nodiscard]] const std::filesystem::path &socket_path() const noexcept { return socket_path_; }
	[[nodiscard]] const std::filesystem::path &config_path() const noexcept { return config_path_; }
	[[nodiscard]] const std::filesystem::path &dir() const noexcept { return dir_; }
	[[nodiscard]] datadog::ipc_server &server() noexcept { return server_; }
	[[nodiscard]] bool shutdown_callback_called() const noexcept {
		return shutdown_callback_called_.load(std::memory_order_acquire);
	}

	template <typename T>
	[[nodiscard]] std::future<T> run(std::function<boost::asio::awaitable<T>()> operation) {
		return run_on_control<T>(control_, std::move(operation));
	}
	template <typename T> [[nodiscard]] T query_value(std::function<T()> query_fn) {
		auto future =
		    run<T>([query_fn = std::move(query_fn)] { return query_coro<T>(std::move(query_fn)); });
		expect_ready(future);
		return future.get();
	}
	[[nodiscard]] std::expected<void, std::string> start_server() {
		return query_value<std::expected<void, std::string>>([this] { return server_.start(); });
	}
	// Sets the draining flag on the control strand (doc 05 shutdown step 1).
	void set_draining() {
		(void)query_value<bool>([this] {
			server_.set_draining();
			return server_.draining();
		});
	}

	// One IPC call over a fresh connection (doc 07).
	[[nodiscard]] std::expected<datadog::ipc_response, datadog::ipc_error>
	call(std::string command, boost::json::value args) {
		return datadog::testing::ipc_call(socket_path_, std::move(command), std::move(args));
	}

  private:
	std::filesystem::path dir_;
	std::filesystem::path socket_path_;
	std::filesystem::path config_path_;
	datadog::worker_pool pool_{1};
	datadog::control_plane control_;
	datadog::component_manager manager_;
	datadog::ipc_server server_;
	std::atomic<bool> shutdown_callback_called_{false};
};

boost::json::object
ipc_args(std::initializer_list<std::pair<std::string_view, boost::json::value>> items) {
	boost::json::object args;
	for (const auto &[key, value] : items) {
		args.emplace(key, value);
	}
	return args;
}

// Polls a predicate until true or the deadline (used for asynchronously-set flags).
template <typename F> bool wait_until_true(const F &predicate) {
	for (int attempt = 0; attempt < kPollAttempts; ++attempt) {
		if (predicate()) {
			return true;
		}
		std::this_thread::sleep_for(kPollInterval);
	}
	return predicate();
}

// The error of a response known to carry one (the !ok responses built/parsed in these tests).
[[nodiscard]] datadog::ipc_error error_of(const datadog::ipc_response &response) {
	return response.error.value_or(datadog::ipc_error{});
}

} // namespace

TEST(IpcProtocolTest, ParseRequestValid) {
	const auto request = datadog::parse_request(
	    R"({"id": 7, "cmd": "set", "args": {"component": "a", "key": "k", "value": "debug"}})");
	ASSERT_TRUE(request.has_value());
	EXPECT_EQ(request->id, 7U);
	EXPECT_EQ(request->cmd, "set");
	ASSERT_TRUE(request->args.is_object());
	EXPECT_EQ((*request->args.as_object().if_contains("component")).as_string(), "a");
}

TEST(IpcProtocolTest, ParseRequestDefaultsAndRejectsMalformed) {
	const auto minimal = datadog::parse_request(R"({"cmd": "list"})");
	ASSERT_TRUE(minimal.has_value());
	EXPECT_EQ(minimal->id, 0U);
	EXPECT_TRUE(minimal->args.is_object());
	EXPECT_TRUE(minimal->args.as_object().empty());
	EXPECT_FALSE(datadog::parse_request("not json").has_value());
	EXPECT_FALSE(datadog::parse_request(R"([1, 2])").has_value());
	EXPECT_FALSE(datadog::parse_request(R"({"id": 1})").has_value());   // no cmd
	EXPECT_FALSE(datadog::parse_request(R"({"cmd": 42})").has_value()); // cmd not a string
	EXPECT_FALSE(datadog::parse_request(R"({"cmd": "x", "args": 1})").has_value());
	EXPECT_FALSE(datadog::parse_request(R"({"cmd": "x", "id": -3})").has_value());
	const auto bad = datadog::parse_request("not json");
	ASSERT_FALSE(bad.has_value());
	EXPECT_EQ(bad.error().code, "bad_request");
}

TEST(IpcProtocolTest, ResponseRoundTrip) {
	const datadog::ipc_response ok_response{
	    .id = 3,
	    .ok = true,
	    .result = boost::json::object{{"component", "foo#0"}},
	    .error = std::nullopt,
	};
	const auto line = datadog::serialize_response(ok_response);
	EXPECT_EQ(line.find('\n'), std::string::npos); // single line (doc 07)
	const auto parsed = datadog::parse_response(line);
	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ(parsed->id, 3U);
	ASSERT_TRUE(parsed->ok);
	EXPECT_EQ((*parsed->result.as_object().if_contains("component")).as_string(), "foo#0");

	const datadog::ipc_response error_response{
	    .id = 4,
	    .ok = false,
	    .result = boost::json::value{nullptr},
	    .error =
	        datadog::ipc_error{.code = "unknown_component", .message = "no component named 'baz'"},
	};
	const auto parsed_error = datadog::parse_response(datadog::serialize_response(error_response));
	ASSERT_TRUE(parsed_error.has_value());
	EXPECT_FALSE(parsed_error->ok);
	ASSERT_TRUE(parsed_error->error.has_value());
	EXPECT_EQ(error_of(*parsed_error).code, "unknown_component");
	EXPECT_EQ(error_of(*parsed_error).message, "no component named 'baz'");
	EXPECT_FALSE(datadog::parse_response("garbage").has_value());
}

TEST(IpcProtocolTest, RequestRoundTrip) {
	const datadog::ipc_request request{
	    .id = 9,
	    .cmd = "get",
	    .args = boost::json::object{{"component", "a"}, {"key", "log_level"}},
	};
	const auto parsed = datadog::parse_request(datadog::serialize_request(request));
	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ(parsed->id, 9U);
	EXPECT_EQ(parsed->cmd, "get");
	EXPECT_EQ((*parsed->args.as_object().if_contains("key")).as_string(), "log_level");
}

TEST(IpcProtocolTest, SocketPathFromParams) {
	const auto defaulted = datadog::socket_path_from_params({});
	ASSERT_TRUE(defaulted.has_value());
	EXPECT_EQ(*defaulted, std::filesystem::path{std::string(datadog::kDefaultSocketPath)});
	const auto custom =
	    datadog::socket_path_from_params({{"socket", std::string("/tmp/custom.sock")}});
	ASSERT_TRUE(custom.has_value());
	EXPECT_EQ(*custom, std::filesystem::path("/tmp/custom.sock"));
	const auto wrong_type = datadog::socket_path_from_params({{"socket", std::int64_t{42}}});
	EXPECT_FALSE(wrong_type.has_value());
}

TEST(IpcProtocolTest, PeerCredentialsComeFromSoPeercred) {
	// A real connected Unix socket pair: SO_PEERCRED must report this process (doc 07).
	const auto dir = temp_dir_for("peercred");
	const auto path = dir / "pair.sock";
	boost::asio::io_context io_context;
	boost::asio::local::stream_protocol::acceptor acceptor(
	    io_context, boost::asio::local::stream_protocol::endpoint(path.string()));
	boost::asio::local::stream_protocol::socket client(io_context);
	boost::system::error_code error;
	const auto connect_result =
	    client.connect(boost::asio::local::stream_protocol::endpoint(path.string()), error);
	(void)connect_result;
	ASSERT_FALSE(error);
	boost::asio::local::stream_protocol::socket server_side(io_context);
	const auto accept_result = acceptor.accept(server_side, error);
	(void)accept_result;
	ASSERT_FALSE(error);
	const auto peer = datadog::query_peer_credentials(server_side);
	EXPECT_EQ(peer.uid, static_cast<std::uint32_t>(::geteuid()));
	EXPECT_EQ(peer.gid, static_cast<std::uint32_t>(::getegid()));
	EXPECT_EQ(peer.pid, static_cast<std::uint32_t>(::getpid()));
	// The user-name lookup is a separate (potentially blocking) step, run off the control strand
	// by the server (doc 05); here it is called directly on the test thread.
	const auto user_name = datadog::lookup_user_name(peer.uid);
	EXPECT_FALSE(user_name.empty()); // a local passwd entry must exist for the euid
	std::error_code fs_error;
	std::filesystem::remove_all(dir, fs_error);
}

TEST(IpcServerTest, StartBindsSocketWith0660AndListIsEmpty) {
	ipc_fixture fixture;
	const auto started = fixture.start_server();
	ASSERT_TRUE(started.has_value()) << started.error();
	std::error_code error;
	ASSERT_TRUE(std::filesystem::exists(fixture.socket_path(), error));
	// Permissions 0660: owner root, group datadog — the only authorization layer (doc 07).
	const auto perms = std::filesystem::status(fixture.socket_path(), error).permissions();
	EXPECT_NE((perms & std::filesystem::perms::owner_read) | std::filesystem::perms::owner_write |
	              std::filesystem::perms::group_read | std::filesystem::perms::group_write,
	          std::filesystem::perms::none);
	EXPECT_EQ(perms & std::filesystem::perms::others_read, std::filesystem::perms::none);
	const auto response = fixture.call("list", {});
	ASSERT_TRUE(response.has_value());
	ASSERT_TRUE(response->ok);
	ASSERT_TRUE(response->result.is_array());
	EXPECT_TRUE(response->result.as_array().empty());
}

TEST(IpcServerTest, LoadListGetSetUnloadEndToEnd) {
	ipc_fixture fixture;
	ASSERT_TRUE(fixture.start_server().has_value());

	const auto loaded = fixture.call("load", ipc_args({
	                                             {"plugin", "test_plugin_stay"},
	                                             {"params", boost::json::object{{"count", "5"}}},
	                                         }));
	ASSERT_TRUE(loaded.has_value());
	ASSERT_TRUE(loaded->ok) << error_of(*loaded).message;
	EXPECT_EQ((*loaded->result.as_object().if_contains("component")).as_string(),
	          "test_plugin_stay#0");

	const auto listed = fixture.call("list", {});
	ASSERT_TRUE(listed.has_value() && listed->ok);
	ASSERT_EQ(listed->result.as_array().size(), 1U);
	const auto &row = listed->result.as_array().front().as_object();
	EXPECT_EQ((*row.if_contains("component")).as_string(), "test_plugin_stay#0");
	EXPECT_EQ((*row.if_contains("plugin")).as_string(), "test_plugin_stay");
	EXPECT_EQ((*row.if_contains("state")).as_string(), "running");

	const auto got =
	    fixture.call("get", ipc_args({{"component", "test_plugin_stay#0"}, {"key", "count"}}));
	ASSERT_TRUE(got.has_value() && got->ok);
	EXPECT_EQ(got->result.as_int64(), 5);

	// Hot update through the doc-03 value grammar: "9" parses as an integer (doc 07).
	const auto set = fixture.call(
	    "set", ipc_args({{"component", "test_plugin_stay#0"}, {"key", "count"}, {"value", "9"}}));
	ASSERT_TRUE(set.has_value() && set->ok);
	const auto got_after =
	    fixture.call("get", ipc_args({{"component", "test_plugin_stay#0"}, {"key", "count"}}));
	ASSERT_TRUE(got_after.has_value() && got_after->ok);
	EXPECT_EQ(got_after->result.as_int64(), 9);

	// An enum field parses by name; a bad value is an invalid_value error, a bad key unknown_key.
	const auto set_level = fixture.call(
	    "set",
	    ipc_args({{"component", "test_plugin_stay#0"}, {"key", "log_level"}, {"value", "debug"}}));
	ASSERT_TRUE(set_level.has_value() && set_level->ok);
	const auto got_level =
	    fixture.call("get", ipc_args({{"component", "test_plugin_stay#0"}, {"key", "log_level"}}));
	ASSERT_TRUE(got_level.has_value() && got_level->ok);
	EXPECT_EQ(got_level->result.as_string(), "debug");
	const auto bad_value = fixture.call(
	    "set",
	    ipc_args({{"component", "test_plugin_stay#0"}, {"key", "count"}, {"value", "notanumber"}}));
	ASSERT_TRUE(bad_value.has_value());
	EXPECT_FALSE(bad_value->ok);
	EXPECT_EQ(error_of(*bad_value).code, "invalid_value");
	const auto bad_key = fixture.call(
	    "set", ipc_args({{"component", "test_plugin_stay#0"}, {"key", "nope"}, {"value", "1"}}));
	ASSERT_TRUE(bad_key.has_value() && !bad_key->ok);
	EXPECT_EQ(error_of(*bad_key).code, "unknown_key");
	const auto bad_component =
	    fixture.call("get", ipc_args({{"component", "ghost"}, {"key", "count"}}));
	ASSERT_TRUE(bad_component.has_value() && !bad_component->ok);
	EXPECT_EQ(error_of(*bad_component).code, "unknown_component");

	const auto unloaded = fixture.call("unload", ipc_args({{"component", "test_plugin_stay#0"}}));
	ASSERT_TRUE(unloaded.has_value() && unloaded->ok);
	const auto listed_after = fixture.call("list", {});
	ASSERT_TRUE(listed_after.has_value() && listed_after->ok);
	EXPECT_TRUE(listed_after->result.as_array().empty());
	const auto unloaded_again =
	    fixture.call("unload", ipc_args({{"component", "test_plugin_stay#0"}}));
	ASSERT_TRUE(unloaded_again.has_value() && !unloaded_again->ok);
	EXPECT_EQ(error_of(*unloaded_again).code, "unknown_component");
}

TEST(IpcServerTest, SchemaAndDump) {
	ipc_fixture fixture;
	ASSERT_TRUE(fixture.start_server().has_value());

	const auto schema = fixture.call("schema", ipc_args({{"plugin", "test_plugin_stay"}}));
	ASSERT_TRUE(schema.has_value() && schema->ok);
	const auto &fields = (*schema->result.as_object().if_contains("fields")).as_array();
	// common_config::log_level comes first (base-class fields first, doc 03).
	ASSERT_FALSE(fields.empty());
	const auto &first = fields.front().as_object();
	EXPECT_EQ((*first.if_contains("name")).as_string(), "log_level");
	EXPECT_EQ((*first.if_contains("type")).as_string(), "string");
	EXPECT_EQ((*first.if_contains("default")).as_string(), "info");
	bool found_count = false;
	for (const auto &field : fields) {
		if ((*field.as_object().if_contains("name")).as_string() == "count") {
			found_count = true;
			EXPECT_EQ((*field.as_object().if_contains("type")).as_string(), "integer");
			EXPECT_EQ((*field.as_object().if_contains("default")).as_int64(), 1);
		}
	}
	EXPECT_TRUE(found_count);

	const auto bad_schema = fixture.call("schema", ipc_args({{"plugin", "no_such_plugin"}}));
	ASSERT_TRUE(bad_schema.has_value() && !bad_schema->ok);
	EXPECT_EQ(error_of(*bad_schema).code, "unknown_plugin");

	const auto loaded = fixture.call("load", ipc_args({
	                                             {"plugin", "test_plugin_stay"},
	                                             {"params", boost::json::object{{"count", "5"}}},
	                                         }));
	ASSERT_TRUE(loaded.has_value() && loaded->ok);

	const auto dump_all = fixture.call("dump", {});
	ASSERT_TRUE(dump_all.has_value() && dump_all->ok);
	const auto *component_dump = dump_all->result.as_object().if_contains("test_plugin_stay#0");
	ASSERT_NE(component_dump, nullptr);
	EXPECT_EQ((*component_dump->as_object().if_contains("count")).as_int64(), 5);

	const auto dump_one = fixture.call("dump", ipc_args({{"component", "test_plugin_stay#0"}}));
	ASSERT_TRUE(dump_one.has_value() && dump_one->ok);
	EXPECT_EQ((*dump_one->result.as_object().if_contains("count")).as_int64(), 5);

	const auto dump_unknown = fixture.call("dump", ipc_args({{"component", "ghost"}}));
	ASSERT_TRUE(dump_unknown.has_value() && !dump_unknown->ok);
	EXPECT_EQ(error_of(*dump_unknown).code, "unknown_component");
}

TEST(IpcServerTest, StatusReportsDaemonInfo) {
	ipc_fixture fixture;
	ASSERT_TRUE(fixture.start_server().has_value());
	const auto status = fixture.call("status", {});
	ASSERT_TRUE(status.has_value() && status->ok);
	const auto &result = status->result.as_object();
	EXPECT_FALSE((*result.if_contains("version")).as_string().empty());
	EXPECT_GE((*result.if_contains("uptime_seconds")).as_double(), 0.0);
	// Small non-negative integers come back from the JSON round trip as int64.
	EXPECT_EQ((*result.if_contains("components")).as_int64(), 0);
	EXPECT_EQ((*result.if_contains("plugins")).as_int64(), 0);
	EXPECT_TRUE(result.if_contains("dropped_logs") != nullptr);
}

TEST(IpcServerTest, ReloadReconcilesTheConfigFile) {
	ipc_fixture fixture;
	ASSERT_TRUE(fixture.start_server().has_value());

	write_text_file(fixture.config_path(), "[test_plugin_stay]\ncount: 5\n");
	const auto first = fixture.call("reload", {});
	ASSERT_TRUE(first.has_value());
	ASSERT_TRUE(first->ok);
	ASSERT_EQ((*first->result.as_object().if_contains("created")).as_array().size(), 1U);
	EXPECT_EQ((*first->result.as_object().if_contains("created")).as_array().front().as_string(),
	          "test_plugin_stay#0");

	// A malformed file is an invalid_config error and leaves the running component untouched.
	write_text_file(fixture.config_path(), "[test_plugin_stay\n");
	const auto broken = fixture.call("reload", {});
	ASSERT_TRUE(broken.has_value());
	EXPECT_FALSE(broken->ok);
	EXPECT_EQ(error_of(*broken).code, "invalid_config");
	EXPECT_NE(error_of(*broken).message.find("1:"), std::string::npos);
	const auto still_there = fixture.call("list", {});
	ASSERT_TRUE(still_there.has_value() && still_there->ok);
	EXPECT_EQ(still_there->result.as_array().size(), 1U);

	// Removing the section removes the component (doc 06).
	write_text_file(fixture.config_path(), "[core]\nthreads: 1\n");
	const auto second = fixture.call("reload", {});
	ASSERT_TRUE(second.has_value() && second->ok);
	EXPECT_EQ((*second->result.as_object().if_contains("removed")).as_array().front().as_string(),
	          "test_plugin_stay#0");
	const auto listed = fixture.call("list", {});
	ASSERT_TRUE(listed.has_value() && listed->ok);
	EXPECT_TRUE(listed->result.as_array().empty());
}

TEST(IpcServerTest, UnknownCommandAndMalformedLine) {
	ipc_fixture fixture;
	ASSERT_TRUE(fixture.start_server().has_value());
	const auto unknown = fixture.call("frobnicate", {});
	ASSERT_TRUE(unknown.has_value());
	EXPECT_FALSE(unknown->ok);
	EXPECT_EQ(error_of(*unknown).code, "unknown_command");
	const auto raw = datadog::testing::raw_exchange(fixture.socket_path(), "this is not json\n");
	ASSERT_TRUE(raw.has_value());
	const auto parsed = datadog::parse_response(*raw);
	ASSERT_TRUE(parsed.has_value());
	EXPECT_FALSE(parsed->ok);
	EXPECT_EQ(error_of(*parsed).code, "bad_request");
}

TEST(IpcServerTest, DrainingRejectsMutatingCommandsButNotReadOnly) {
	ipc_fixture fixture;
	ASSERT_TRUE(fixture.start_server().has_value());
	fixture.set_draining();
	ASSERT_TRUE(fixture.server().draining());

	const auto set =
	    fixture.call("set", ipc_args({{"component", "x"}, {"key", "k"}, {"value", "1"}}));
	ASSERT_TRUE(set.has_value());
	EXPECT_FALSE(set->ok);
	EXPECT_EQ(error_of(*set).code, "shutting_down");
	for (const auto &command : {"load", "unload", "reload"}) {
		const auto rejected =
		    fixture.call(command, ipc_args({{"component", "x"}, {"plugin", "x"}}));
		ASSERT_TRUE(rejected.has_value());
		EXPECT_FALSE(rejected->ok) << command;
		EXPECT_EQ(error_of(*rejected).code, "shutting_down") << command;
	}
	// Read-only commands stay available while draining (doc 07).
	const auto list = fixture.call("list", {});
	ASSERT_TRUE(list.has_value() && list->ok);
	const auto status = fixture.call("status", {});
	ASSERT_TRUE(status.has_value() && status->ok);
}

TEST(IpcServerTest, ShutdownCommandSetsDrainingAndTriggersTheCallback) {
	ipc_fixture fixture;
	ASSERT_TRUE(fixture.start_server().has_value());
	const auto shutdown = fixture.call("shutdown", {});
	ASSERT_TRUE(shutdown.has_value() && shutdown->ok);
	// The callback is posted after the response was written (doc 05).
	EXPECT_TRUE(wait_until_true([&fixture] { return fixture.shutdown_callback_called(); }));
	EXPECT_TRUE(fixture.server().draining());
	// Draining was set synchronously by the command: later mutating commands are rejected.
	const auto set =
	    fixture.call("set", ipc_args({{"component", "x"}, {"key", "k"}, {"value", "1"}}));
	ASSERT_TRUE(set.has_value());
	EXPECT_FALSE(set->ok);
	EXPECT_EQ(error_of(*set).code, "shutting_down");
	// A second shutdown is rejected as well.
	const auto again = fixture.call("shutdown", {});
	ASSERT_TRUE(again.has_value());
	EXPECT_FALSE(again->ok);
	EXPECT_EQ(error_of(*again).code, "shutting_down");
}

TEST(IpcServerTest, AuditLineContainsCommandAndPeerCredentials) {
	ipc_fixture fixture;
	// Capture the logs on a file sink (doc 04); the audit channel is "audit" (doc 07).
	const auto log_path = fixture.dir() / "daemon.log";
	const auto target = datadog::parse_log_target("file:" + log_path.string());
	ASSERT_TRUE(target.has_value());
	datadog::logging_config logging_config{};
	logging_config.target = *target;
	const auto started = datadog::start_logging(logging_config);
	ASSERT_TRUE(started.has_value()) << started.error();
	ASSERT_TRUE(fixture.start_server().has_value());

	const auto response = fixture.call("list", {});
	ASSERT_TRUE(response.has_value() && response->ok);
	// Let the asynchronous sink drain, then flush and remove the sinks (doc 04).
	datadog::stop_logging();

	const std::ifstream log_file(log_path);
	std::ostringstream content;
	content << log_file.rdbuf();
	const auto text = content.str();
	EXPECT_NE(text.find("[audit]"), std::string::npos);
	EXPECT_NE(text.find("cmd=list"), std::string::npos);
	EXPECT_NE(text.find("uid=" + std::to_string(::geteuid())), std::string::npos);
	EXPECT_NE(text.find("pid=" + std::to_string(::getpid())), std::string::npos);
	EXPECT_NE(text.find("gid=" + std::to_string(::getegid())), std::string::npos);
}
