// src/core/testing/test_plugin_stay.cpp
// Test plugin whose component stays running until it is cancelled — for the component_manager
// tests (doc 06): reconcile updates, stop waits and the removal protocol need a component whose
// run() does not return spontaneously. Built as libtest_plugin_stay.so next to test_datadog_core.

#include <datadog/config.hpp>
#include <datadog/plugin_api.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/config.hpp>
#include <boost/describe/class.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

struct stay_config : datadog::common_config {
	datadog::config_atomic<std::int64_t> count{1};
};

// Described in the same (anonymous) namespace as the struct so that ADL finds the descriptors.
BOOST_DESCRIBE_STRUCT(stay_config, (datadog::common_config), (count))

class stay_component final : public datadog::component {
  public:
	stay_component(std::string name, boost::asio::any_io_executor executor, stay_config cfg)
	    : name_(std::move(name)), executor_(std::move(executor)), cfg_(std::move(cfg)),
	      ref_(datadog::make_config_ref(cfg_)) {}

	[[nodiscard]] std::string_view component_name() const noexcept override { return name_; }
	[[nodiscard]] std::string_view plugin_name() const noexcept override {
		return "test_plugin_stay";
	}
	const datadog::config_ref &config() noexcept override { return ref_; }

	auto run() -> boost::asio::awaitable<void> override {
		boost::asio::steady_timer timer(executor_, std::chrono::hours{1});
		// The wait ends on cancellation (doc 05) or after an hour; either way run() returns.
		// as_tuple: the cancellation is delivered as an error_code, not thrown.
		co_await timer.async_wait(boost::asio::as_tuple(boost::asio::use_awaitable));
		co_return;
	}

  private:
	std::string name_;
	boost::asio::any_io_executor executor_;
	stay_config cfg_; ///< declared before ref_: the config_ref closures bind to it
	datadog::config_ref ref_;
};

// Named functions (not lambdas with local variables): the descriptor below is an extern "C"
// variable, and GCC rejects local declarations inside its initializer.
datadog::config_schema describe_stay_config() { return datadog::make_schema(stay_config{}); }

std::unique_ptr<datadog::component> create_stay_component(const datadog::create_params &params) {
	const auto schema = describe_stay_config();
	auto cfg = datadog::config_builder<stay_config>::from_params(params.params, schema);
	if (!cfg) {
		throw std::invalid_argument("invalid config: " + cfg.error());
	}
	return std::make_unique<stay_component>(params.component_name, params.executor,
	                                        std::move(*cfg));
}

} // namespace

extern "C" BOOST_SYMBOL_EXPORT const datadog::plugin_descriptor kDatadogPlugin = {
    .name = "test_plugin_stay",
    .abi_version = datadog::kPluginAbiVersion,
    .describe_config = &describe_stay_config,
    .create = &create_stay_component,
};
