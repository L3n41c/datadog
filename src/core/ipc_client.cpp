// src/core/ipc_client.cpp — the client side of the doc 07 protocol, used by datadogctl (doc 05:
// its own io_context, one co_spawn'd coroutine) and by the tests: connect to the control Unix
// socket, send one request line, wait for one response line.

#include <datadog/ipc.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/buffers_iterator.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/streambuf.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/json/object.hpp>

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <utility>

namespace datadog {

ipc_client::ipc_client(boost::asio::any_io_executor executor, std::filesystem::path socket_path)
    : executor_(std::move(executor)), socket_path_(std::move(socket_path)) {}

auto ipc_client::call(std::string cmd, boost::json::value args)
    -> boost::asio::awaitable<std::expected<ipc_response, ipc_error>> {
	// A null args is normalized to an empty object: the server rejects non-object "args".
	if (args.is_null()) {
		args = boost::json::object{};
	}
	const ipc_request request{
	    .id = next_id_++,
	    .cmd = std::move(cmd),
	    .args = std::move(args),
	};
	boost::asio::local::stream_protocol::socket socket(executor_);
	const boost::asio::local::stream_protocol::endpoint endpoint(socket_path_.string());
	auto [connect_error] =
	    co_await socket.async_connect(endpoint, boost::asio::as_tuple(boost::asio::use_awaitable));
	if (connect_error) {
		co_return std::unexpected(ipc_error{
		    .code = "io_error",
		    .message =
		        "cannot connect to '" + socket_path_.string() + "': " + connect_error.message(),
		});
	}
	const std::string request_line = serialize_request(request) + '\n';
	auto [write_error, written] =
	    co_await boost::asio::async_write(socket, boost::asio::buffer(request_line),
	                                      boost::asio::as_tuple(boost::asio::use_awaitable));
	(void)written;
	if (write_error) {
		co_return std::unexpected(
		    ipc_error{.code = "io_error", .message = "write failed: " + write_error.message()});
	}
	boost::asio::streambuf buffer;
	auto [read_error, bytes] = co_await boost::asio::async_read_until(
	    socket, buffer, '\n', boost::asio::as_tuple(boost::asio::use_awaitable));
	if (read_error) {
		co_return std::unexpected(
		    ipc_error{.code = "io_error", .message = "read failed: " + read_error.message()});
	}
	std::string response_line{boost::asio::buffers_begin(buffer.data()),
	                          boost::asio::buffers_begin(buffer.data()) +
	                              static_cast<std::ptrdiff_t>(bytes)};
	if (!response_line.empty() && response_line.back() == '\n') {
		response_line.pop_back();
	}
	co_return parse_response(response_line);
}

} // namespace datadog
