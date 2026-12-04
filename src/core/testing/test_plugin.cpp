// src/core/testing/test_plugin.cpp
// Test plugin shared library for the plugin_registry tests (doc 02): exports kDatadogPlugin with
// a small component whose config has two fields on top of common_config. Build variant:
// TEST_PLUGIN_BAD_ABI exports a descriptor with a wrong abi_version.

#include <datadog/config.hpp>
#include <datadog/plugin_api.hpp>

#include <boost/asio/awaitable.hpp>
#include <boost/config.hpp>
#include <boost/describe/class.hpp>

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

struct test_plugin_config : datadog::common_config {
	datadog::config_atomic<bool> enabled{true};
	datadog::config_atomic<std::int64_t> count{1};
};

// Described in the same (anonymous) namespace as the struct so that ADL finds the descriptors.
BOOST_DESCRIBE_STRUCT(test_plugin_config, (datadog::common_config), (enabled, count))

class test_plugin_component final : public datadog::component {
  public:
	test_plugin_component(std::string name, test_plugin_config cfg)
	    : name_(std::move(name)), cfg_(std::move(cfg)), ref_(datadog::make_config_ref(cfg_)) {}

	[[nodiscard]] std::string_view component_name() const noexcept override { return name_; }
	[[nodiscard]] std::string_view plugin_name() const noexcept override { return "test_plugin"; }
	const datadog::config_ref &config() noexcept override { return ref_; }
	auto run() -> boost::asio::awaitable<void> override { co_return; }

  private:
	std::string name_;
	test_plugin_config cfg_; ///< declared before ref_: the config_ref closures bind to it
	datadog::config_ref ref_;
};

// Named functions (not lambdas with local variables): the descriptor below is an extern "C"
// variable, and GCC rejects local declarations inside its initializer.
datadog::config_schema describe_test_config() { return datadog::make_schema(test_plugin_config{}); }

std::unique_ptr<datadog::component> create_test_component(const datadog::create_params &params) {
	const auto schema = describe_test_config();
	auto cfg = datadog::config_builder<test_plugin_config>::from_params(params.params, schema);
	if (!cfg) {
		throw std::invalid_argument("invalid config: " + cfg.error());
	}
	return std::make_unique<test_plugin_component>(params.component_name, std::move(*cfg));
}

} // namespace

#ifdef TEST_PLUGIN_BAD_ABI
inline constexpr std::uint32_t kTestPluginAbiVersion = datadog::kPluginAbiVersion + 1;
#else
inline constexpr std::uint32_t kTestPluginAbiVersion = datadog::kPluginAbiVersion;
#endif

extern "C" BOOST_SYMBOL_EXPORT const datadog::plugin_descriptor kDatadogPlugin = {
    .name = "test_plugin",
    .abi_version = kTestPluginAbiVersion,
    .describe_config = &describe_test_config,
    .create = &create_test_component,
};
