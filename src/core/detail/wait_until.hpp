// src/core/detail/wait_until.hpp
// Shared suspension helper for control-strand coroutines (docs 05, 06, 07): suspends until
// `woken` is set, by waiting on a never-expiring timer bound to `signal`'s cancellation slot —
// the emission cancels the wait and the loop re-checks `woken`. The slot is connected
// synchronously, before any suspension, so an emission can never be missed. Internal to
// libdatadog_core.so (not installed); the tests reach it through the core sources.

#pragma once

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <atomic>
#include <chrono>
#include <memory>

namespace datadog::detail {

/// Coroutine parameters are taken by value: they are copied into the coroutine frame, so they
/// stay valid for the whole suspension (doc 05).
inline auto wait_until(boost::asio::any_io_executor strand,
                       std::shared_ptr<boost::asio::cancellation_signal> signal,
                       std::shared_ptr<std::atomic<bool>> woken) -> boost::asio::awaitable<void> {
	while (!woken->load(std::memory_order_acquire)) {
		boost::asio::steady_timer timer(strand, std::chrono::hours{1});
		// as_tuple: the cancellation of the wait is delivered as an error_code, not thrown.
		auto [wait_error] = co_await timer.async_wait(boost::asio::bind_cancellation_slot(
		    signal->slot(), boost::asio::as_tuple(boost::asio::use_awaitable)));
		if (!wait_error) {
			continue; // spurious timer expiry: re-check `woken` and wait again
		}
	}
}

} // namespace datadog::detail
