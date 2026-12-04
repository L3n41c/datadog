// src/core/detail/dev_log_backend.hpp
// Fallback syslog backend for a local input socket such as /dev/log (doc 04): Boost 1.92's
// syslog_backend has no unix-socket implementation, so this small backend sends RFC3164
// datagrams directly over a connected AF_UNIX datagram socket.

#pragma once

#include <datadog/logging.hpp>

#include <boost/asio/buffer.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/local/datagram_protocol.hpp>
#include <boost/log/core/record_view.hpp>
#include <boost/log/sinks/basic_sink_backend.hpp>
#include <boost/system/detail/error_code.hpp>

#include <filesystem>
#include <string>

#include "log_formatters.hpp"

namespace datadog::detail {

/// RFC3164 facility for user-level messages (RFC 3164 §4.1.1): PRI = facility * 8 + severity.
inline constexpr int kSyslogUserFacility = 1;

/// Formats the RFC3164 line "<PRI>datadog: <message>" used by the local syslog backend, with the
/// user facility encoded in PRI (same facility as the remote syslog backend's
/// keywords::facility = syslog::user).
[[nodiscard]] inline std::string make_syslog_line(
    boost::log::record_view const &record,
    boost::log::sinks::basic_formatted_sink_backend<char>::string_type const &message) {
	const int priority = (kSyslogUserFacility * 8) + syslog_priority(record_severity(record));
	return "<" + std::to_string(priority) + ">datadog: " + message;
}

/// Fallback backend sending RFC3164 datagrams to a local syslog input socket.
class dev_log_backend : public boost::log::sinks::basic_formatted_sink_backend<char> {
  public:
	explicit dev_log_backend(const std::filesystem::path &socket_path) : socket_(io_context_) {
		boost::system::error_code out_error;
		// The error_code overloads return the error (nodiscard), so capture it.
		connected_ = !socket_.connect(
		    boost::asio::local::datagram_protocol::endpoint(socket_path.string()), out_error);
		if (connected_) {
			// Datagrams to a local syslog input are best-effort: a receiver that stopped
			// draining must never block the feeding thread, so consume() sends on a
			// non-blocking socket and drops the datagram on would_block.
			const boost::system::error_code nb_error = socket_.non_blocking(true, out_error);
			connected_ = !nb_error;
		}
		if (!connected_) {
			const boost::system::error_code close_error = socket_.close(out_error);
			(void)close_error;
		}
	}

	/// Whether the socket connected to the syslog input. When false (e.g. a stale socket file
	/// left behind by a stopped syslog daemon) every record would be silently dropped, so
	/// start_logging() installs the stderr backend instead of this one.
	[[nodiscard]] bool connected() const noexcept { return connected_; }

	/// Whether synchronous sends on the socket would block. Always true for a connected
	/// backend: consume() can drop a datagram but never blocks the feeding thread.
	[[nodiscard]] bool non_blocking() const { return socket_.non_blocking(); }

	void consume(boost::log::record_view const &record, string_type const &message) {
		const std::string line = make_syslog_line(record, message);
		boost::system::error_code send_error;
		// Best effort on a non-blocking socket: logging must never throw nor block the
		// feeding thread; a would_block datagram is dropped.
		(void)socket_.send(boost::asio::buffer(line.data(), line.size()), 0, send_error);
	}

  private:
	boost::asio::io_context io_context_;
	boost::asio::local::datagram_protocol::socket socket_;
	bool connected_;
};

} // namespace datadog::detail
