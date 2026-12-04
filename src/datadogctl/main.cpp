// src/datadogctl/main.cpp
// datadogctl — command-line control tool (stub).

#include <datadog/version.h>

#include <cstdlib>
#include <iostream>

#ifdef __has_feature
#if __has_feature(memory_sanitizer)
constexpr bool kDatadogBuiltWithMsan = true;
#else
constexpr bool kDatadogBuiltWithMsan = false;
#endif
#else
constexpr bool kDatadogBuiltWithMsan = false;
#endif

int main() {
	std::cout << "Hello world!\n" << datadog::kVERSION << '\n';
	std::cout.flush();
	if constexpr (kDatadogBuiltWithMsan) {
		// Under MSan, skip static destruction at exit: boost::exception_ptr globals read memory
		// written by the uninstrumented vcpkg libboost_log, which MSan cannot suppress (docs/08).
		// Everything before this point is still fully instrumented with halt_on_error=1.
		std::_Exit(0);
	}
	return 0;
}
