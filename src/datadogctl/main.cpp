// src/datadogctl/main.cpp — the datadogctl CLI executable (doc 07): parse the command line
// (cli.hpp), handle --help/--version, then send one command to the daemon and print the
// response, exit code 0 on ok:true / 1 on error.

#include "cli.hpp"

#include <datadog/version.h>

#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <vector>

#ifdef __has_feature
#if __has_feature(memory_sanitizer)
constexpr bool kDatadogBuiltWithMsan = true;
#else
constexpr bool kDatadogBuiltWithMsan = false;
#endif
#else
constexpr bool kDatadogBuiltWithMsan = false;
#endif

int main(int argc, char *argv[]) {
	// The program name (argv[0]) is not an argument: command_line_parser takes args without it.
	const std::span<char *const> argv_span(argv, static_cast<std::size_t>(argc));
	std::vector<std::string> args;
	args.reserve(argv_span.size());
	for (std::size_t index = 1; index < argv_span.size(); ++index) {
		args.emplace_back(argv_span.at(index));
	}
	// Bare --help / --version fast path: no Boost.Program_options call (MSan, docs/08).
	const auto early = datadog::ctl::early_flag_of(args);
	if (early == datadog::ctl::early_flag::help) {
		std::cout << datadog::ctl::usage_text();
		std::cout.flush(); // before _Exit under MSan: the buffered text must not be lost
		if constexpr (kDatadogBuiltWithMsan) {
			std::_Exit(0);
		}
		return 0;
	}
	if (early == datadog::ctl::early_flag::version) {
		std::cout << "datadogctl " << datadog::kVERSION << '\n';
		std::cout.flush();
		if constexpr (kDatadogBuiltWithMsan) {
			std::_Exit(0);
		}
		return 0;
	}
	const auto options = datadog::ctl::parse_cli(args);
	if (!options) {
		std::cerr << "datadogctl: " << options.error() << '\n' << datadog::ctl::usage_text();
		return 1;
	}
	if (options->help) {
		std::cout << datadog::ctl::usage_text();
		return 0;
	}
	if (options->version) {
		std::cout << "datadogctl " << datadog::kVERSION << '\n';
		std::cout.flush();
		if constexpr (kDatadogBuiltWithMsan) {
			// Under MSan, skip static destruction at exit: boost::exception_ptr globals read
			// memory written by the uninstrumented vcpkg libboost_log, which MSan cannot
			// suppress (docs/08). Everything before this point is still fully instrumented.
			std::_Exit(0);
		}
		return 0;
	}
	const int exit_code = datadog::ctl::run(*options);
	if constexpr (kDatadogBuiltWithMsan) {
		std::_Exit(exit_code);
	}
	return exit_code;
}
