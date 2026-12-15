// Unit tests for the datadogctl executable: CLI parsing and response formatting (doc 07), plus
// the client run against a missing socket (exit code 1).

#include "cli.hpp"

#include <datadog/ipc.hpp>
#include <datadog/version.h>

#include <boost/json/array.hpp>
#include <boost/json/object.hpp>
#include <boost/json/value.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

[[nodiscard]] std::expected<datadog::ctl::cli_options, std::string>
parse(const std::vector<std::string> &args) {
	return datadog::ctl::parse_cli(args);
}

[[nodiscard]] std::string arg_of(const datadog::ctl::cli_options &options, std::string_view key) {
	const auto *found = options.args.as_object().if_contains(key);
	return found != nullptr ? std::string(found->as_string()) : std::string{};
}

// Exercises one no-argument command: parses, takes no args, and rejects a stray argument.
void expect_simple_command(std::string_view command) {
	const auto options = parse({std::string(command)});
	ASSERT_TRUE(options.has_value()) << command;
	EXPECT_EQ(options->command, command);
	ASSERT_TRUE(options->args.is_object());
	EXPECT_TRUE(options->args.as_object().empty()) << command;
	EXPECT_FALSE(parse({std::string(command), "extra"}).has_value()) << command;
}

} // namespace

TEST(DatadogctlTest, VersionIsNotEmpty) { EXPECT_FALSE(datadog::kVERSION.empty()); }

TEST(DatadogctlCliTest, HelpAndVersionFlags) {
	const auto help = parse({"--help"});
	ASSERT_TRUE(help.has_value());
	EXPECT_TRUE(help->help);
	const auto version = parse({"--version"});
	ASSERT_TRUE(version.has_value());
	EXPECT_TRUE(version->version);
	EXPECT_NE(datadog::ctl::usage_text().find("load"), std::string::npos);
}

TEST(DatadogctlCliTest, EarlyFlagFastPath) {
	using datadog::ctl::early_flag;
	EXPECT_EQ(datadog::ctl::early_flag_of({"--version"}), early_flag::version);
	EXPECT_EQ(datadog::ctl::early_flag_of({"-v"}), early_flag::version);
	EXPECT_EQ(datadog::ctl::early_flag_of({"--help"}), early_flag::help);
	EXPECT_EQ(datadog::ctl::early_flag_of({"-h"}), early_flag::help);
	EXPECT_EQ(datadog::ctl::early_flag_of({}), early_flag::none);
	EXPECT_EQ(datadog::ctl::early_flag_of({"list"}), early_flag::none);
	EXPECT_EQ(datadog::ctl::early_flag_of({"--socket", "/tmp/s.sock", "--version"}),
	          early_flag::none);
}

TEST(DatadogctlCliTest, SimpleCommandsTakeNoArguments) {
	expect_simple_command("list");
	expect_simple_command("status");
	expect_simple_command("reload");
	expect_simple_command("shutdown");
}

TEST(DatadogctlCliTest, SocketOption) {
	const auto options = parse({"--socket", "/tmp/custom.sock", "list"});
	ASSERT_TRUE(options.has_value());
	EXPECT_EQ(options->socket_path, std::filesystem::path("/tmp/custom.sock"));
	const auto defaulted = parse({"list"});
	ASSERT_TRUE(defaulted.has_value());
	EXPECT_EQ(defaulted->socket_path,
	          std::filesystem::path{std::string(datadog::kDefaultSocketPath)});
}

TEST(DatadogctlCliTest, ComponentCommands) {
	const auto dump_all = parse({"dump"});
	ASSERT_TRUE(dump_all.has_value());
	EXPECT_TRUE(dump_all->args.as_object().empty());
	const auto dump_one = parse({"dump", "bar-prod"});
	ASSERT_TRUE(dump_one.has_value());
	EXPECT_EQ(arg_of(*dump_one, "component"), "bar-prod");

	const auto schema = parse({"schema", "myplugin"});
	ASSERT_TRUE(schema.has_value());
	EXPECT_EQ(arg_of(*schema, "plugin"), "myplugin");
	const auto unload = parse({"unload", "bar-prod"});
	ASSERT_TRUE(unload.has_value());
	EXPECT_EQ(arg_of(*unload, "component"), "bar-prod");

	const auto get = parse({"get", "bar-prod", "log_level"});
	ASSERT_TRUE(get.has_value());
	EXPECT_EQ(arg_of(*get, "component"), "bar-prod");
	EXPECT_EQ(arg_of(*get, "key"), "log_level");

	// The set value stays a raw string: the daemon parses it with the config grammar (doc 07).
	const auto set = parse({"set", "bar-prod", "interval", "20s"});
	ASSERT_TRUE(set.has_value());
	EXPECT_EQ(arg_of(*set, "value"), "20s");

	EXPECT_FALSE(parse({"get", "only-one"}).has_value());
	EXPECT_FALSE(parse({"set", "c", "k"}).has_value());
	EXPECT_FALSE(parse({"schema"}).has_value());
	EXPECT_FALSE(parse({"dump", "a", "b"}).has_value());
}

TEST(DatadogctlCliTest, LoadParsesKeyValuePairsAndName) {
	const auto options = parse({"load", "myplugin", "count: 5", "name: prod"});
	ASSERT_TRUE(options.has_value());
	EXPECT_EQ(options->command, "load");
	EXPECT_EQ(arg_of(*options, "plugin"), "myplugin");
	EXPECT_EQ(arg_of(*options, "name"), "prod");
	const auto *params = options->args.as_object().if_contains("params");
	ASSERT_NE(params, nullptr);
	EXPECT_EQ((*params->as_object().if_contains("count")).as_string(), "5");

	const auto no_params = parse({"load", "myplugin"});
	ASSERT_TRUE(no_params.has_value());
	EXPECT_EQ(no_params->args.as_object().if_contains("params"), nullptr);

	EXPECT_FALSE(parse({"load"}).has_value());
	EXPECT_FALSE(parse({"load", "p", "nocolon"}).has_value());
}

TEST(DatadogctlCliTest, Errors) {
	EXPECT_FALSE(parse({}).has_value()); // missing command
	EXPECT_FALSE(parse({"frobnicate"}).has_value());
	EXPECT_FALSE(parse({"--bogus", "list"}).has_value());
}

TEST(DatadogctlCliTest, FormatResultListTable) {
	boost::json::array rows;
	rows.emplace_back(
	    boost::json::object{{"component", "bar-prod"}, {"plugin", "bar"}, {"state", "running"}});
	rows.emplace_back(
	    boost::json::object{{"component", "foo#0"}, {"plugin", "foo"}, {"state", "stopped"}});
	const auto result = boost::json::value{std::move(rows)};
	const auto text = datadog::ctl::format_result("list", result);
	for (const std::string_view expected :
	     {"COMPONENT", "PLUGIN", "STATE", "bar-prod", "foo#0", "running"}) {
		EXPECT_NE(text.find(expected), std::string::npos) << expected;
	}
	// One header line + two rows.
	EXPECT_EQ(static_cast<std::size_t>(std::ranges::count(text, '\n')), 3U);
}

TEST(DatadogctlCliTest, FormatResultPrettyAndCompact) {
	const auto dump = datadog::ctl::format_result(
	    "dump", boost::json::object{{"count", 5}, {"tags", boost::json::array{"a", "b"}}});
	EXPECT_NE(dump.find("{\n"), std::string::npos);
	EXPECT_NE(dump.find("\"count\": 5"), std::string::npos);
	EXPECT_NE(dump.find("[\n"), std::string::npos);

	// A string value is printed bare, null as "ok", other values compact (doc 07).
	EXPECT_EQ(datadog::ctl::format_result("get", boost::json::value{"debug"}), "debug");
	EXPECT_EQ(datadog::ctl::format_result("set", boost::json::value{nullptr}), "ok");
	EXPECT_EQ(datadog::ctl::format_result("get", boost::json::value{42}), "42");
}

TEST(DatadogctlTest, RunAgainstMissingSocketReturnsOne) {
	datadog::ctl::cli_options options;
	options.command = "list";
	options.socket_path = "/nonexistent/dir/datadog.sock";
	EXPECT_EQ(datadog::ctl::run(options), 1);
}
