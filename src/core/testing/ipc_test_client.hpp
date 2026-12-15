// src/core/testing/ipc_test_client.hpp — test helpers for the doc 07 IPC control plane: a
// one-shot ipc_client call over a fresh connection, and a raw line exchange (to exercise
// malformed requests). Used by test_datadog_core and test_datadogd. Not installed.

#pragma once

#include <datadog/ipc.hpp>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
// co_spawn is declared through the BOOST_ASIO_INITFN_AUTO_RESULT_TYPE macros, so
// misc-include-cleaner cannot map the symbol to this public header.
#include <boost/asio/co_spawn.hpp> // NOLINT(misc-include-cleaner)
#include <boost/asio/io_context.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/json/value.hpp>
#include <boost/system/detail/error_code.hpp>

#include <array>
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <utility>

namespace datadog::testing {

/// The coroutine body of ipc_call, as a plain function: a capturing lambda coroutine would trip
/// cppcoreguidelines-avoid-capturing-lambda-coroutines. The client is passed as a
/// reference_wrapper BY VALUE: a reference coroutine parameter would dangle if the caller's
/// object died while the frame is suspended.
inline auto
ipc_call_coro(std::reference_wrapper<ipc_client> client, std::string command,
              boost::json::value args,
              std::shared_ptr<std::promise<std::expected<ipc_response, ipc_error>>> promise)
    -> boost::asio::awaitable<void> {
	promise->set_value(co_await client.get().call(std::move(command), std::move(args)));
}

/// Sends one IPC request over a fresh connection (own io_context) and returns the parsed
/// response (doc 07).
[[nodiscard]] inline std::expected<ipc_response, ipc_error>
ipc_call(const std::filesystem::path &socket_path, std::string command, boost::json::value args) {
	boost::asio::io_context io_context;
	ipc_client client(io_context.get_executor(), socket_path);
	const auto promise = std::make_shared<std::promise<std::expected<ipc_response, ipc_error>>>();
	auto future = promise->get_future();
	// NOLINTNEXTLINE(misc-include-cleaner) — co_spawn is macro-declared, unmappable
	boost::asio::co_spawn(
	    io_context.get_executor(),
	    ipc_call_coro(std::ref(client), std::move(command), std::move(args), promise),
	    [promise](const std::exception_ptr &error) mutable {
		    if (error != nullptr) {
			    promise->set_exception(error);
		    }
	    });
	io_context.run();
	return future.get();
}

/// Sends one raw line (no JSON validation) and returns the raw response line — used to exercise
/// malformed requests. Synchronous Asio calls are fine here: this runs on the test thread, not
/// on a daemon executor. The socket member functions send/receive are used instead of the free
/// functions boost::asio::write/read_until: their header mapping differs between clang-tidy
/// versions, while the members come from the already-included stream_protocol header.
[[nodiscard]] inline std::expected<std::string, std::string>
raw_exchange(const std::filesystem::path &socket_path, const std::string &line) {
	boost::asio::io_context io_context;
	boost::asio::local::stream_protocol::socket socket(io_context);
	boost::system::error_code error;
	const auto connect_result =
	    socket.connect(boost::asio::local::stream_protocol::endpoint(socket_path.string()), error);
	(void)connect_result; // bytes transferred: irrelevant for a Unix stream connect
	if (error) {
		return std::unexpected("connect: " + error.message());
	}
	const auto sent = socket.send(boost::asio::buffer(line), 0, error);
	(void)sent;
	if (error) {
		return std::unexpected("write: " + error.message());
	}
	std::string response_line;
	constexpr std::size_t kChunkSize = 4096;
	std::array<char, kChunkSize> chunk{};
	for (;;) {
		const auto received = socket.receive(boost::asio::buffer(chunk), 0, error);
		if (error) {
			return std::unexpected("read: " + error.message());
		}
		response_line.append(chunk.data(), received);
		if (response_line.contains('\n')) {
			break;
		}
	}
	if (const auto newline = response_line.find('\n'); newline != std::string::npos) {
		response_line.erase(newline);
	}
	if (!response_line.empty() && response_line.back() == '\r') {
		response_line.pop_back();
	}
	return response_line;
}

} // namespace datadog::testing
