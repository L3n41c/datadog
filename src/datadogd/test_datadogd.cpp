// Unit tests for the datadogd executable: command line parsing (doc 07) and an end-to-end daemon
// run over a temporary Unix socket (doc 05 startup/shutdown sequences, doc 07 commands).

#include "cli.hpp"
#include "daemon.hpp"

#include <datadog/ipc.hpp>
#include <datadog/version.h>

#include <boost/json/object.hpp>

#include <gtest/gtest.h>

#include "testing/ipc_test_client.hpp"

#include <atomic>
#include <chrono>
#include <expected>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// getpid() for unique temp dirs: glibc declares it via bits headers, hence the local NOLINT
// (misc-include-cleaner) — same pattern as test_datadog_core.cpp.
// NOLINTNEXTLINE(misc-include-cleaner)
#include <unistd.h>

#ifndef DATADOG_TEST_PLUGIN_DIR
#define DATADOG_TEST_PLUGIN_DIR "."
#endif

namespace {

std::filesystem::path temp_dir_for(const std::string &label) {
	static std::atomic<int> counter{0};
	auto dir = std::filesystem::temp_directory_path() /
	           ("datadog-datadogd-test-" + std::to_string(::getpid()) + "-" + label + "-" +
	            std::to_string(counter.fetch_add(1, std::memory_order_relaxed)));
	std::filesystem::create_directories(dir);
	return dir;
}

void write_text_file(const std::filesystem::path &path, std::string_view text) {
	std::ofstream out(path);
	out << text;
}

constexpr std::chrono::milliseconds kPollInterval{5};
constexpr int kPollAttempts = 2000;

// Polls until the predicate is true (the daemon starts asynchronously on its own thread).
template <typename F> bool wait_until_true(const F &predicate) {
	for (int attempt = 0; attempt < kPollAttempts; ++attempt) {
		if (predicate()) {
			return true;
		}
		std::this_thread::sleep_for(kPollInterval);
	}
	return predicate();
}

std::string daemon_config(const std::filesystem::path &log_path,
                          const std::filesystem::path &socket_path, bool with_component) {
	std::string text = "[core]\nlog_target: file:" + log_path.string() +
	                   "\nthreads: 1\nsocket: " + socket_path.string() +
	                   "\nplugin_path: " + std::string(DATADOG_TEST_PLUGIN_DIR) + "\n";
	if (with_component) {
		text += "\n[test_plugin_stay]\ncount: 5\n";
	}
	return text;
}

// One IPC call, with a hard failure on transport error or !ok; returns the response.
[[nodiscard]] datadog::ipc_response
expect_ok(std::expected<datadog::ipc_response, datadog::ipc_error> result) {
	if (!result.has_value()) {
		ADD_FAILURE() << "transport error: " << result.error().code << ": "
		              << result.error().message;
		return datadog::ipc_response{};
	}
	if (!result->ok) {
		const auto error = result->error.value_or(datadog::ipc_error{});
		ADD_FAILURE() << "command error: " << error.code << ": " << error.message;
		return datadog::ipc_response{};
	}
	return std::move(*result);
}

// Checks the doc 07 read commands against the running daemon (status + list).
void check_status_and_list(const std::filesystem::path &socket_path) {
	const auto status = expect_ok(datadog::testing::ipc_call(socket_path, "status", {}));
	EXPECT_FALSE((*status.result.as_object().if_contains("version")).as_string().empty());
	EXPECT_EQ((*status.result.as_object().if_contains("components")).as_int64(), 1);

	const auto listed = expect_ok(datadog::testing::ipc_call(socket_path, "list", {}));
	ASSERT_EQ(listed.result.as_array().size(), 1U);
	const auto &row = listed.result.as_array().front().as_object();
	EXPECT_EQ((*row.if_contains("component")).as_string(), "test_plugin_stay#0");
	EXPECT_EQ((*row.if_contains("state")).as_string(), "running");
}

// The args object of a get/set on the test component.
boost::json::object component_key_args(std::string_view key, std::optional<std::string> value) {
	boost::json::object args;
	args.emplace("component", "test_plugin_stay#0");
	args.emplace("key", key);
	if (value) {
		args.emplace("value", std::move(*value));
	}
	return args;
}

// Checks get/set on the loaded component (the doc-03 value grammar types "9" as an integer).
void check_get_and_set(const std::filesystem::path &socket_path) {
	const auto got = expect_ok(
	    datadog::testing::ipc_call(socket_path, "get", component_key_args("count", std::nullopt)));
	EXPECT_EQ(got.result.as_int64(), 5);
	(void)expect_ok(
	    datadog::testing::ipc_call(socket_path, "set", component_key_args("count", "9")));
	const auto got_after = expect_ok(
	    datadog::testing::ipc_call(socket_path, "get", component_key_args("count", std::nullopt)));
	EXPECT_EQ(got_after.result.as_int64(), 9);
}

// Reloads with the component section removed: the component must be gone (doc 06).
void check_reload_removes(const std::filesystem::path &socket_path,
                          const std::filesystem::path &config_path,
                          const std::filesystem::path &log_path) {
	write_text_file(config_path, daemon_config(log_path, socket_path, false));
	const auto reloaded = expect_ok(datadog::testing::ipc_call(socket_path, "reload", {}));
	const auto &removed = (*reloaded.result.as_object().if_contains("removed")).as_array();
	ASSERT_EQ(removed.size(), 1U);
	EXPECT_EQ(removed.front().as_string(), "test_plugin_stay#0");
	const auto listed = expect_ok(datadog::testing::ipc_call(socket_path, "list", {}));
	EXPECT_TRUE(listed.result.as_array().empty());
}

} // namespace

TEST(DatadogdTest, VersionIsNotEmpty) { EXPECT_FALSE(datadog::kVERSION.empty()); }

TEST(DatadogdCliTest, HelpAndVersionFlags) {
	const auto help = datadog::daemon::parse_cli({"--help"});
	ASSERT_TRUE(help.has_value());
	EXPECT_TRUE(help->help);
	const auto version = datadog::daemon::parse_cli({"-v"});
	ASSERT_TRUE(version.has_value());
	EXPECT_TRUE(version->version);
}

TEST(DatadogdCliTest, ConfigOptionAndDefault) {
	const auto custom = datadog::daemon::parse_cli({"--config", "/tmp/custom.conf"});
	ASSERT_TRUE(custom.has_value());
	EXPECT_EQ(custom->config_file, std::filesystem::path("/tmp/custom.conf"));
	const auto eq_form = datadog::daemon::parse_cli({"--config=/tmp/eq.conf"});
	ASSERT_TRUE(eq_form.has_value());
	EXPECT_EQ(eq_form->config_file, std::filesystem::path("/tmp/eq.conf"));
	const auto defaulted = datadog::daemon::parse_cli({});
	ASSERT_TRUE(defaulted.has_value());
	EXPECT_EQ(defaulted->config_file,
	          std::filesystem::path{std::string(datadog::daemon::kDefaultConfigPath)});
}

TEST(DatadogdCliTest, UnknownOptionAndPositionalAreErrors) {
	EXPECT_FALSE(datadog::daemon::parse_cli({"--bogus"}).has_value());
	EXPECT_FALSE(datadog::daemon::parse_cli({"extra"}).has_value());
}

TEST(DatadogdCliTest, UsageMentionsConfig) {
	EXPECT_NE(datadog::daemon::usage_text().find("--config"), std::string::npos);
}

TEST(DatadogdCliTest, EarlyFlagFastPath) {
	using datadog::daemon::early_flag;
	EXPECT_EQ(datadog::daemon::early_flag_of({"--version"}), early_flag::version);
	EXPECT_EQ(datadog::daemon::early_flag_of({"-v"}), early_flag::version);
	EXPECT_EQ(datadog::daemon::early_flag_of({"--help"}), early_flag::help);
	EXPECT_EQ(datadog::daemon::early_flag_of({"-h"}), early_flag::help);
	EXPECT_EQ(datadog::daemon::early_flag_of({}), early_flag::none);
	EXPECT_EQ(datadog::daemon::early_flag_of({"--config", "x.conf"}), early_flag::none);
	EXPECT_EQ(datadog::daemon::early_flag_of({"--version", "--config", "x.conf"}),
	          early_flag::none);
}

TEST(DatadogdDaemonTest, MissingConfigFileReturnsOne) {
	EXPECT_EQ(datadog::daemon::run_daemon("/nonexistent/dir/datadog.conf"), 1);
}

TEST(DatadogdDaemonTest, UnwritableLogTargetReturnsOne) {
	const auto dir = temp_dir_for("badlog");
	const auto config_path = dir / "datadog.conf";
	// A relative file path is rejected by the logging config (doc 04).
	write_text_file(config_path, "[core]\nlog_target: file:relative.log\n");
	EXPECT_EQ(datadog::daemon::run_daemon(config_path), 1);
	std::error_code error;
	std::filesystem::remove_all(dir, error);
}

TEST(DatadogdDaemonTest, EndToEndOverTempSocket) {
	const auto dir = temp_dir_for("daemon");
	const auto socket_path = dir / "datadog.sock";
	const auto log_path = dir / "daemon.log";
	const auto config_path = dir / "datadog.conf";
	write_text_file(config_path, daemon_config(log_path, socket_path, true));

	std::atomic<int> exit_code{-1};
	std::thread daemon_thread([&] {
		exit_code.store(datadog::daemon::run_daemon(config_path), std::memory_order_release);
	});

	// Startup is asynchronous (the server binds on the control strand): wait for the socket file.
	ASSERT_TRUE(wait_until_true([&] {
		std::error_code error;
		return std::filesystem::exists(socket_path, error);
	}));

	check_status_and_list(socket_path);
	check_get_and_set(socket_path);
	check_reload_removes(socket_path, config_path, log_path);

	// shutdown (doc 05): the response arrives, then the daemon runs its shutdown sequence.
	(void)expect_ok(datadog::testing::ipc_call(socket_path, "shutdown", {}));
	daemon_thread.join();
	EXPECT_EQ(exit_code.load(std::memory_order_acquire), 0);
	// stop_accept() unlinked the socket file (doc 07).
	std::error_code error;
	EXPECT_FALSE(std::filesystem::exists(socket_path, error));
	std::filesystem::remove_all(dir, error);
}
