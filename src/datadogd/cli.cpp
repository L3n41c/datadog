// src/datadogd/cli.cpp — Boost.Program_options parsing of the datadogd command line (doc 07).

#include "cli.hpp"

#include <boost/program_options/errors.hpp>
#include <boost/program_options/options_description.hpp>
#include <boost/program_options/parsers.hpp>
#include <boost/program_options/positional_options.hpp>
#include <boost/program_options/value_semantic.hpp>
#include <boost/program_options/variables_map.hpp>

#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace datadog::daemon {

namespace {

[[nodiscard]] boost::program_options::options_description make_options() {
	boost::program_options::options_description description{"datadogd — Datadog agent daemon"};
	description.add_options()("help,h", "print this help and exit")("version,v",
	                                                                "print the version and exit")(
	    "config,c", boost::program_options::value<std::string>(),
	    "path of the configuration file (default /etc/datadog/datadog.conf)");
	return description;
}

// Hidden catch-all for positional tokens, so they can be rejected explicitly (doc 07: datadogd
// takes no positional argument).
[[nodiscard]] boost::program_options::options_description make_hidden_options() {
	boost::program_options::options_description description;
	description.add_options()("positional",
	                          boost::program_options::value<std::vector<std::string>>());
	return description;
}

} // namespace

// A literal, not built from po::options_description: the --help fast path must not construct po
// objects, because under MSan the uninstrumented libboost_program_options reads/writes memory that
// instrumented code then touches (docs/08).
std::string_view usage_text() {
	return "Usage: datadogd [options]\n"
	       "\n"
	       "Options:\n"
	       "  -h [ --help ]        print this help and exit\n"
	       "  -v [ --version ]     print the version and exit\n"
	       "  -c [ --config ] arg  path of the configuration file (default "
	       "/etc/datadog/datadog.conf)\n";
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
	po::options_description description = make_options();
	description.add(make_hidden_options());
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
	if (variables.contains("positional")) {
		return std::unexpected("unexpected argument '" +
		                       variables.at("positional").as<std::vector<std::string>>().front() +
		                       "'");
	}
	cli_options options;
	if (variables.contains("help")) {
		options.help = true;
	}
	if (variables.contains("version")) {
		options.version = true;
	}
	if (variables.contains("config")) {
		options.config_file = variables.at("config").as<std::string>();
	}
	return options;
}

} // namespace datadog::daemon
