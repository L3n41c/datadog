// src/core/plugin_api.cpp
// Out-of-line destructor of component so its vtable and typeinfo are exported from
// libdatadog_core.so exactly once (doc 02).

#include <datadog/plugin_api.hpp>

namespace datadog {

component::~component() = default;

} // namespace datadog
