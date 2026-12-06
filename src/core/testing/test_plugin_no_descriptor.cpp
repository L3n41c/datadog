// src/core/testing/test_plugin_no_descriptor.cpp
// Test plugin shared library that does NOT export kDatadogPlugin: exercises the
// missing_descriptor error path of plugin_registry::load (doc 02).

#include <boost/config.hpp>
#include <datadog/version.h>

#include <string_view>

extern "C" BOOST_SYMBOL_EXPORT const std::string_view kVERSION = datadog::kVERSION;
