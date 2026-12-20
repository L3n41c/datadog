// src/datadogctl/cli.cpp — Boost.Program_options parsing (doc 07), response formatting and the
// Asio client run of datadogctl.

#include "cli.hpp"

#include <datadog/ipc.hpp>

#include <boost/asio/awaitable.hpp>
// co_spawn is declared through the BOOST_ASIO_INITFN_AUTO_RESULT_TYPE macros, so
// misc-include-cleaner cannot map the symbol to this public header.
#include <boost/asio/co_spawn.hpp> // NOLINT(misc-include-cleaner)
#include <boost/asio/io_context.hpp>
#include <boost/json/array.hpp>
#include <boost/json/object.hpp>
#include <boost/json/serialize.hpp>
#include <boost/program_options/errors.hpp>
#include <boost/program_options/options_description.hpp>
#include <boost/program_options/parsers.hpp>
#include <boost/program_options/positional_options.hpp>
#include <boost/program_options/value_semantic.hpp>
#include <boost/program_options/variables_map.hpp>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <expected>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace datadog::ctl {

namespace {

[[nodiscard]] boost::program_options::options_description make_options() {
	namespace po = boost::program_options;
	po::options_description description{"datadogctl options"};
	description.add_options()("help,h", "print this help and exit")("version,v",
	                                                                "print the version and exit")(
	    "socket,s", po::value<std::string>(),
	    "control socket path (default /run/datadog/datadog.sock)")(
	    "positional", po::value<std::vector<std::string>>(), "command and its arguments");
	return description;
}

/// Trims ASCII whitespace from both ends (the `key: value` pairs of `load` allow spaces around
/// the colon, doc 07).
[[nodiscard]] std::string_view trim(std::string_view text) {
	const auto is_space = [](char character) { return character == ' ' || character == '\t'; };
	std::size_t begin = 0;
	while (begin < text.size() && is_space(text.at(begin))) {
		++begin;
	}
	std::size_t end = text.size();
	while (end > begin && is_space(text.at(end - 1))) {
		--end;
	}
	return text.substr(begin, end - begin);
}

[[nodiscard]] std::expected<void, std::string> fail_with(const std::string &command,
                                                         std::string message) {
	return std::unexpected("command '" + command + "': " + std::move(message));
}

// --- Per-command argument builders (one small function each, doc 07 usage) ---

std::expected<void, std::string> build_no_args(const cli_options &options,
                                               const std::vector<std::string> &positional) {
	if (positional.size() != 1) {
		return fail_with(options.command, "takes no arguments");
	}
	return {};
}

std::expected<void, std::string> build_dump(cli_options &options,
                                            const std::vector<std::string> &positional) {
	if (positional.size() > 2) {
		return fail_with(options.command, "takes at most one argument (the component name)");
	}
	if (positional.size() == 2) {
		options.args.as_object().emplace("component", positional.at(1));
	}
	return {};
}

std::expected<void, std::string> build_one_arg(cli_options &options,
                                               const std::vector<std::string> &positional,
                                               std::string_view key) {
	if (positional.size() != 2) {
		return fail_with(options.command, "takes exactly one argument");
	}
	options.args.as_object().emplace(key, positional.at(1));
	return {};
}

std::expected<void, std::string> build_get(cli_options &options,
                                           const std::vector<std::string> &positional) {
	if (positional.size() != 3) {
		return fail_with(options.command, "takes <component> <key>");
	}
	options.args.as_object().emplace("component", positional.at(1));
	options.args.as_object().emplace("key", positional.at(2));
	return {};
}

std::expected<void, std::string> build_set(cli_options &options,
                                           const std::vector<std::string> &positional) {
	if (positional.size() != 4) {
		return fail_with(options.command, "takes <component> <key> <value>");
	}
	options.args.as_object().emplace("component", positional.at(1));
	options.args.as_object().emplace("key", positional.at(2));
	// The value stays a string: the daemon parses it with the config value grammar (doc 07).
	options.args.as_object().emplace("value", positional.at(3));
	return {};
}

std::expected<void, std::string> build_load(cli_options &options,
                                            const std::vector<std::string> &positional) {
	if (positional.size() < 2) {
		return fail_with(options.command, "takes a plugin name, then optional key: value pairs");
	}
	options.args.as_object().emplace("plugin", positional.at(1));
	boost::json::object params;
	for (std::size_t index = 2; index < positional.size(); ++index) {
		const std::string &pair = positional.at(index);
		const auto colon = pair.find(':');
		if (colon == std::string::npos) {
			return fail_with(options.command, "argument '" + pair + "' must be key: value");
		}
		const std::string key = std::string(trim(pair.substr(0, colon)));
		const std::string value = std::string(trim(pair.substr(colon + 1)));
		if (key.empty()) {
			return fail_with(options.command, "argument '" + pair + "' must be key: value");
		}
		if (key == "name") {
			// `name: <value>` selects the explicit component name (like the config file).
			options.args.as_object().emplace("name", value);
		} else {
			params.emplace(key, value);
		}
	}
	if (!params.empty()) {
		options.args.as_object().emplace("params", std::move(params));
	}
	return {};
}

[[nodiscard]] std::expected<cli_options, std::string>
build_command(cli_options options, const std::vector<std::string> &positional) {
	options.command = positional.front();
	std::expected<void, std::string> built;
	if (options.command == "list" || options.command == "status" || options.command == "reload" ||
	    options.command == "shutdown") {
		built = build_no_args(options, positional);
	} else if (options.command == "dump") {
		built = build_dump(options, positional);
	} else if (options.command == "schema") {
		built = build_one_arg(options, positional, "plugin");
	} else if (options.command == "unload") {
		built = build_one_arg(options, positional, "component");
	} else if (options.command == "get") {
		built = build_get(options, positional);
	} else if (options.command == "set") {
		built = build_set(options, positional);
	} else if (options.command == "load") {
		built = build_load(options, positional);
	} else {
		return std::unexpected("command '" + options.command + "': unknown command (see --help)");
	}
	if (!built) {
		return std::unexpected(built.error());
	}
	return options;
}

/// Pretty-prints a JSON value with 2-space indentation (doc 07: dump/schema are pretty-printed
/// client-side; Boost.JSON's serialize is single-line only). The recursion depth is bounded by
/// the JSON document's depth, which Boost.JSON's parser itself caps (parse_options max_depth),
/// so the rule is objectively inapplicable here (AGENTS.md).
// NOLINTNEXTLINE(misc-no-recursion)
void pretty_into(const boost::json::value &value, std::string &out, std::size_t indent) {
	const std::string pad(indent, ' ');
	const std::string inner_pad(indent + 2, ' ');
	if (value.is_object()) {
		const auto &object = value.as_object();
		if (object.empty()) {
			out += "{}";
			return;
		}
		out += "{\n";
		bool first = true;
		for (const auto &[key, entry] : object) {
			if (!first) {
				out += ",\n";
			}
			first = false;
			out += inner_pad + boost::json::serialize(boost::json::value{key}) + ": ";
			pretty_into(entry, out, indent + 2);
		}
		out += '\n' + pad + '}';
	} else if (value.is_array()) {
		const auto &array = value.as_array();
		if (array.empty()) {
			out += "[]";
			return;
		}
		out += "[\n";
		bool first = true;
		for (const auto &entry : array) {
			if (!first) {
				out += ",\n";
			}
			first = false;
			out += inner_pad;
			pretty_into(entry, out, indent + 2);
		}
		out += '\n' + pad + ']';
	} else {
		out += boost::json::serialize(value);
	}
}

/// One row of the `list` table: {component, plugin, state} as strings.
struct list_row {
	std::string component;
	std::string plugin;
	std::string state;
};

[[nodiscard]] std::string cell_of(const boost::json::object &object, std::string_view key) {
	const auto *found = object.if_contains(key);
	return found != nullptr && found->is_string() ? std::string(found->as_string()) : std::string{};
}

[[nodiscard]] std::string format_list(const boost::json::value &result) {
	constexpr std::string_view kComponentHeader = "COMPONENT";
	constexpr std::string_view kPluginHeader = "PLUGIN";
	constexpr std::string_view kStateHeader = "STATE";
	std::vector<list_row> rows;
	std::size_t component_width = kComponentHeader.size();
	std::size_t plugin_width = kPluginHeader.size();
	for (const auto &entry : result.as_array()) {
		if (!entry.is_object()) {
			continue;
		}
		const auto &object = entry.as_object();
		list_row row{
		    .component = cell_of(object, "component"),
		    .plugin = cell_of(object, "plugin"),
		    .state = cell_of(object, "state"),
		};
		component_width = std::max(component_width, row.component.size());
		plugin_width = std::max(plugin_width, row.plugin.size());
		rows.push_back(std::move(row));
	}
	const auto pad_to = [](const std::string &text, std::size_t width) {
		return text + std::string(width - text.size() + 2, ' ');
	};
	std::ostringstream out;
	out << pad_to(std::string(kComponentHeader), component_width)
	    << pad_to(std::string(kPluginHeader), plugin_width) << kStateHeader << '\n';
	for (const auto &row : rows) {
		out << pad_to(row.component, component_width) << pad_to(row.plugin, plugin_width)
		    << row.state << '\n';
	}
	return out.str();
}

/// The coroutine body of run(), as a plain function: a capturing lambda coroutine would trip
/// cppcoreguidelines-avoid-capturing-lambda-coroutines.
auto call_coro(std::reference_wrapper<ipc_client> client, std::string command,
               boost::json::value args,
               std::shared_ptr<std::promise<std::expected<ipc_response, ipc_error>>> promise)
    -> boost::asio::awaitable<void> {
	promise->set_value(co_await client.get().call(std::move(command), std::move(args)));
}

} // namespace

// A literal, not built from po::options_description: the --help fast path must not construct po
// objects, because under MSan the uninstrumented libboost_program_options reads/writes memory that
// instrumented code then touches (docs/08).
std::string_view usage_text() {
	return "Usage: datadogctl [--socket <path>] <command> [args...]\n"
	       "\n"
	       "Commands:\n"
	       "  list                          list the running components\n"
	       "  status                        daemon info: version, uptime, counts\n"
	       "  schema <plugin>               the plugin's config schema\n"
	       "  dump [component]              config of one component, or of all\n"
	       "  get <component> <key>         one parameter value\n"
	       "  set <component> <key> <value> apply one parameter at runtime\n"
	       "  load <plugin> [key: value...] instantiate a component now\n"
	       "                                (name: <value> selects the component name)\n"
	       "  unload <component>            stop and destroy a component\n"
	       "  reload                        re-read the config file and reconcile\n"
	       "  shutdown                      graceful shutdown\n"
	       "\n"
	       "Options:\n"
	       "  -h [ --help ]         print this help and exit\n"
	       "  -v [ --version ]      print the version and exit\n"
	       "  -s [ --socket ] arg   control socket path (default /run/datadog/datadog.sock)\n";
}

early_flag early_flag_of(const std::vector<std::string> &args) {
	if (args.size() != 1) {
		return early_flag::none;
	}
	const std::string &only = args.front();
	if (only == "--help" || only == "-h") {
		return early_flag::help;
	}
	if (only == "--version" || only == "-v") {
		return early_flag::version;
	}
	return early_flag::none;
}

std::expected<cli_options, std::string> parse_cli(const std::vector<std::string> &args) {
	namespace po = boost::program_options;
	const auto description = make_options();
	po::positional_options_description positional;
	positional.add("positional", -1);
	po::variables_map variables;
	try {
		po::store(po::command_line_parser(args).options(description).positional(positional).run(),
		          variables);
		po::notify(variables);
	} catch (const po::error &error) {
		return std::unexpected(std::string(error.what()));
	}
	cli_options options;
	if (variables.contains("help")) {
		options.help = true;
	}
	if (variables.contains("version")) {
		options.version = true;
	}
	if (variables.contains("socket")) {
		options.socket_path = variables.at("socket").as<std::string>();
	}
	if (options.help || options.version) {
		return options;
	}
	const auto positional_values = variables.contains("positional")
	                                   ? variables.at("positional").as<std::vector<std::string>>()
	                                   : std::vector<std::string>{};
	if (positional_values.empty()) {
		return std::unexpected("missing command (see --help)");
	}
	return build_command(std::move(options), positional_values);
}

std::string format_result(const std::string &command, const boost::json::value &result) {
	if (command == "list" && result.is_array()) {
		return format_list(result);
	}
	if (command == "dump" || command == "schema") {
		std::string out;
		pretty_into(result, out, 0);
		return out;
	}
	if (result.is_string()) {
		return std::string(result.as_string());
	}
	if (result.is_null()) {
		return "ok";
	}
	return boost::json::serialize(result);
}

int run(const cli_options &options) {
	boost::asio::io_context io_context;
	ipc_client client(io_context.get_executor(), options.socket_path);
	const auto promise = std::make_shared<std::promise<std::expected<ipc_response, ipc_error>>>();
	auto future = promise->get_future();
	// NOLINTNEXTLINE(misc-include-cleaner) — co_spawn is macro-declared, unmappable
	boost::asio::co_spawn(io_context.get_executor(),
	                      call_coro(std::ref(client), options.command, options.args, promise),
	                      [promise](const std::exception_ptr &error) mutable {
		                      if (error != nullptr) {
			                      promise->set_exception(error);
		                      }
	                      });
	io_context.run();
	std::expected<ipc_response, ipc_error> outcome;
	try {
		outcome = future.get();
	} catch (const std::exception &error) {
		std::cerr << "datadogctl: internal: " << error.what() << '\n';
		return 1;
	}
	if (!outcome) {
		std::cerr << "datadogctl: " << outcome.error().code << ": " << outcome.error().message
		          << '\n';
		return 1;
	}
	if (!outcome->ok) {
		const auto error = outcome->error.value_or(ipc_error{});
		std::cerr << "datadogctl: " << error.code << ": " << error.message << '\n';
		return 1;
	}
	std::cout << format_result(options.command, outcome->result) << '\n';
	return 0;
}

} // namespace datadog::ctl
