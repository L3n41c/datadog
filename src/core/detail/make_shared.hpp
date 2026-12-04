// src/core/detail/make_shared.hpp
// boost::make_shared wrapped in its own minimal header: in a translation unit that also includes
// Boost.Log headers, misc-include-cleaner cannot attribute boost::make_shared to its header
// (macro-generated declarations) and flags it, so the wrapper is isolated here.

#pragma once

#include <boost/smart_ptr/make_shared.hpp>
#include <boost/smart_ptr/shared_ptr.hpp>

#include <utility>

namespace datadog::detail {

/// boost::make_shared, isolated in this header (see the header comment).
template <typename T, typename... Args>
[[nodiscard]] boost::shared_ptr<T> make_shared(Args &&...args) {
	return boost::make_shared<T>(std::forward<Args>(args)...);
}

} // namespace datadog::detail
