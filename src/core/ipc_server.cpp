// src/core/ipc_server.cpp — the IPC server of include/datadog/ipc.hpp (doc 07): one Unix stream
// acceptor on the control strand, one co_spawn'd coroutine per connection reading JSON-lines
// requests, SO_PEERCRED audit logging per command, and the draining state of the doc 05
// shutdown sequence. All of it runs on the control strand (doc 05 invariant 1).

#include <datadog/ipc.hpp>

#include "detail/wait_until.hpp"

#include <datadog/component_manager.hpp>
#include <datadog/config.hpp>
#include <datadog/logging.hpp>
#include <datadog/severity.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/buffers_iterator.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/cancellation_type.hpp>
// co_spawn is declared through the BOOST_ASIO_INITFN_AUTO_RESULT_TYPE macros, so
// misc-include-cleaner cannot map the symbol to this public header.
#include <boost/asio/co_spawn.hpp> // NOLINT(misc-include-cleaner)
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/asio/streambuf.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/json/object.hpp>
#include <boost/json/serialize.hpp>
#include <boost/log/sources/record_ostream.hpp>
#include <boost/log/sources/severity_feature.hpp>
#include <boost/system/detail/error_code.hpp>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>

#include <utility>
#include <vector>

// getgrnam / struct group: public C header, same deprecated-headers category as <pwd.h> in
// ipc.cpp (glibc bits/ mapping needs the local NOLINT for misc-include-cleaner).
// NOLINTNEXTLINE(modernize-deprecated-headers,hicpp-deprecated-headers,misc-include-cleaner)
#include <grp.h>
// chown: public C header, same category.
// NOLINTNEXTLINE(modernize-deprecated-headers,hicpp-deprecated-headers,misc-include-cleaner)
#include <unistd.h>

namespace datadog {

namespace detail {

struct ipc_server_state {
	boost::asio::any_io_executor strand;
	std::reference_wrapper<component_manager> manager;
	std::filesystem::path socket_path;
	boost::asio::any_io_executor worker; ///< worker-pool strand for blocking lookups (doc 05)
	command_registry commands;
	std::function<void()> on_shutdown;
	/// Engaged by start(); empty before that.
	std::optional<boost::asio::local::stream_protocol::acceptor> acceptor;
	/// Open connection sockets, so close_connections() can cancel their pending reads.
	std::vector<std::shared_ptr<boost::asio::local::stream_protocol::socket>> connections;
	std::size_t active_connections = 0;
	/// Waiters of wait_connections_closed(), invoked all at once when the last one finishes.
	std::vector<std::function<void()>> close_waiters;
	bool draining = false;
	std::chrono::steady_clock::time_point started_at;
	/// The dedicated "audit" channel of doc 07: `journalctl COMPONENT=audit` with the native
	/// backend (doc 04).
	component_logger audit_logger;
};

} // namespace detail

namespace {

using socket_type = boost::asio::local::stream_protocol::socket;

component_logger &core_log() {
	static component_logger logger = make_component_logger("core", core_log_level());
	return logger;
}

/// The "audit" channel logger (doc 07): its threshold is PINNED at info and does not follow
/// [core] log_level, so the per-command audit line is always emitted even when the core
/// diagnostics are filtered at warning or above.
component_logger make_audit_logger() {
	static config_atomic<severity> audit_level{severity::info};
	return make_component_logger("audit", audit_level);
}

/// Best-effort chown of the socket file to group `datadog` (doc 07: owner root, group datadog).
/// Without root privileges or without the group, the current group is kept and a warning is
/// logged — the 0660 mode still applies either way.
void set_socket_group(const std::filesystem::path &socket_path) noexcept {
	// getgrnam is not thread-safe; use getgrnam_r. NOLINTNEXTLINE(misc-include-cleaner) —
	// struct group / getgrnam_r: glibc bits/ mapping
	constexpr std::size_t kGroupBufferSize = 4096;
	std::array<char, kGroupBufferSize> group_buffer{};
	struct group group_entry{};
	// POSIX getgrnam_r takes a non-const struct group** out-parameter; only gr_gid is read.
	// NOLINTNEXTLINE(misc-const-correctness)
	struct group *resolved_group = nullptr;
	// NOLINTNEXTLINE(misc-include-cleaner) — getgrnam_r: glibc bits/ mapping
	const int lookup_result = ::getgrnam_r("datadog", &group_entry, group_buffer.data(),
	                                       group_buffer.size(), &resolved_group);
	const struct group *datadog_group =
	    (lookup_result == 0 && resolved_group != nullptr) ? resolved_group : nullptr;
	if (datadog_group == nullptr) {
		BOOST_LOG_SEV(core_log(), severity::warning)
		    << "group 'datadog' not found: control socket keeps its current group";
		return;
	}
	// Same trust boundary as start() (doc 02): the path comes from the root-owned config file.
	// no-dd-sa:datadog/cpp-pathtraversal
	// NOLINTNEXTLINE(misc-include-cleaner) — chown: <unistd.h> C API
	if (::chown(socket_path.c_str(), static_cast<uid_t>(-1), datadog_group->gr_gid) != 0) {
		const std::error_code chown_error(errno, std::generic_category());
		BOOST_LOG_SEV(core_log(), severity::warning)
		    << "cannot set group 'datadog' on the control socket: " << chown_error.message();
	}
}

/// The audit line of doc 07, on the dedicated "audit" channel:
/// cmd=set component=bar-prod key=log_level value=debug from user=root uid=0 pid=4242 gid=0
void audit_log(component_logger &logger, const ipc_request &request, const peer_credentials &peer) {
	std::string args_text;
	if (request.args.is_object()) {
		for (const auto &[key, value] : request.args.as_object()) {
			// Strings are logged bare (doc 07 example: value=debug); other values serialized.
			args_text += ' ' + std::string(key) + '=' +
			             (value.is_string() ? std::string(value.as_string())
			                                : boost::json::serialize(value));
		}
	}
	const std::string user = peer.user_name.empty() ? std::string("?") : peer.user_name;
	BOOST_LOG_SEV(logger, severity::info)
	    << "cmd=" << request.cmd << args_text << " from user=" << user << " uid=" << peer.uid
	    << " pid=" << peer.pid << " gid=" << peer.gid;
}

[[nodiscard]] ipc_response make_error(std::uint64_t request_id, ipc_error error) {
	// .result is set explicitly: -Wmissing-field-initializers rejects omitting it.
	return ipc_response{
	    .id = request_id,
	    .ok = false,
	    .result = boost::json::value{nullptr},
	    .error = std::move(error),
	};
}

/// Executes one parsed request on the control strand and builds its response (doc 07). The
/// draining check and the synchronous draining set for `shutdown` happen here, BEFORE any
/// suspension (doc 05 invariant 1).
auto dispatch(std::shared_ptr<detail::ipc_server_state> state, ipc_request request,
              peer_credentials peer) -> boost::asio::awaitable<ipc_response> {
	audit_log(state->audit_logger, request, peer);
	const auto cmd = state->commands.find(request.cmd);
	if (!cmd) {
		co_return make_error(request.id, ipc_error{
		                                     .code = "unknown_command",
		                                     .message = "unknown command '" + request.cmd + "'",
		                                 });
	}
	if (state->draining && cmd->get().kind() != command::effect::read_only) {
		co_return make_error(
		    request.id, ipc_error{.code = "shutting_down", .message = "daemon is shutting down"});
	}
	if (cmd->get().kind() == command::effect::shutdown) {
		// The shutdown command sets draining synchronously, before anything else (doc 05).
		state->draining = true;
	}
	try {
		auto result = co_await cmd->get().execute(request.args);
		if (!result) {
			co_return make_error(request.id, std::move(result.error()));
		}
		co_return ipc_response{
		    .id = request.id,
		    .ok = true,
		    .result = std::move(*result),
		    .error = std::nullopt,
		};
	} catch (const std::exception &error) {
		co_return make_error(request.id, ipc_error{.code = "internal", .message = error.what()});
	} catch (...) {
		co_return make_error(request.id,
		                     ipc_error{.code = "internal", .message = "unknown non-std exception"});
	}
}

/// One connection (doc 07): read request lines, dispatch, write response lines, until EOF,
/// write failure or close_connections(). An ACCEPTED `shutdown` triggers on_shutdown after the
/// response write has been ATTEMPTED — even if the write failed (client disconnected): a
/// half-delivered shutdown must not strand the daemon in draining state (doc 05).
auto serve_connection(std::shared_ptr<detail::ipc_server_state> state,
                      std::shared_ptr<socket_type> socket, peer_credentials peer)
    -> boost::asio::awaitable<void> {
	boost::asio::streambuf buffer;
	for (;;) {
		auto [read_error, bytes] = co_await boost::asio::async_read_until(
		    *socket, buffer, '\n', boost::asio::as_tuple(boost::asio::use_awaitable));
		if (read_error) {
			co_return; // EOF (client gone) or operation_aborted (close_connections)
		}
		std::string line{boost::asio::buffers_begin(buffer.data()),
		                 boost::asio::buffers_begin(buffer.data()) +
		                     static_cast<std::ptrdiff_t>(bytes)};
		buffer.consume(bytes);
		if (!line.empty() && line.back() == '\n') {
			line.pop_back();
		}
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
		}
		auto request = parse_request(line);
		ipc_response response;
		bool shutdown_accepted = false;
		if (!request) {
			response = make_error(0, request.error());
		} else {
			const auto cmd = state->commands.find(request->cmd);
			shutdown_accepted = cmd.has_value() && cmd->get().kind() == command::effect::shutdown;
			response = co_await dispatch(state, std::move(*request), peer);
			// Only an ACCEPTED shutdown triggers the callback: a second `shutdown` while
			// draining is rejected with "shutting_down" and must not re-trigger (doc 05).
			shutdown_accepted = shutdown_accepted && response.ok;
		}
		const std::string out = serialize_response(response) + '\n';
		auto [write_error, written] = co_await boost::asio::async_write(
		    *socket, boost::asio::buffer(out), boost::asio::as_tuple(boost::asio::use_awaitable));
		(void)written;
		if (shutdown_accepted) {
			boost::asio::post(state->strand, [state] { state->on_shutdown(); });
		}
		if (write_error) {
			co_return;
		}
	}
}

/// Registers one accepted connection and co_spawns its serve coroutine; the completion handler
/// runs on the control strand and releases the connection slot + broadcasts to
/// wait_connections_closed().
void spawn_connection(const std::shared_ptr<detail::ipc_server_state> &state,
                      std::shared_ptr<socket_type> socket, peer_credentials peer) {
	state->connections.push_back(socket);
	++state->active_connections;
	const std::weak_ptr<socket_type> weak_socket = socket;
	// NOLINTNEXTLINE(misc-include-cleaner) — co_spawn is macro-declared, unmappable
	boost::asio::co_spawn(state->strand,
	                      serve_connection(state, std::move(socket), std::move(peer)),
	                      [state, weak_socket](const std::exception_ptr &spawn_error) mutable {
		                      if (spawn_error != nullptr) {
			                      try {
				                      std::rethrow_exception(spawn_error);
			                      } catch (const std::exception &what) {
				                      BOOST_LOG_SEV(core_log(), severity::error)
				                          << "ipc connection coroutine failed: " << what.what();
			                      } catch (...) {
				                      BOOST_LOG_SEV(core_log(), severity::error)
				                          << "ipc connection coroutine failed: unknown exception";
			                      }
		                      }
		                      if (const auto live = weak_socket.lock()) {
			                      std::erase_if(state->connections, [&live](const auto &entry) {
				                      return entry == live;
			                      });
		                      }
		                      --state->active_connections;
		                      for (const auto &waiter : std::exchange(state->close_waiters, {})) {
			                      waiter();
		                      }
	                      });
}

/// The getpwuid_r lookup as a coroutine, spawned on a WORKER strand: it can block on
/// network-backed NSS and must never run on the control strand (doc 05).
auto lookup_user_name_coro(std::uint32_t uid) -> boost::asio::awaitable<std::string> {
	co_return lookup_user_name(uid);
}

/// Runs the blocking user-name lookup on a worker strand and returns the result.
auto resolve_user_name(boost::asio::any_io_executor worker, std::uint32_t uid)
    -> boost::asio::awaitable<std::string> {
	// Pre-initialized targets + std::tie instead of a structured binding: GCC's
	// -Wmaybe-uninitialized false-positives on structured bindings of co_spawn results.
	std::string name;
	std::exception_ptr spawn_error;
	// NOLINTNEXTLINE(misc-include-cleaner) — co_spawn is macro-declared, unmappable
	std::tie(spawn_error, name) = co_await boost::asio::co_spawn(
	    worker, lookup_user_name_coro(uid), boost::asio::as_tuple(boost::asio::use_awaitable));
	if (spawn_error != nullptr) {
		co_return std::string{};
	}
	co_return name;
}

/// Accepts connections until the acceptor is closed (stop_accept); one coroutine per
/// connection (doc 07).
auto accept_loop(std::shared_ptr<detail::ipc_server_state> state) -> boost::asio::awaitable<void> {
	if (!state->acceptor.has_value()) {
		co_return; // cannot happen: start() engaged the acceptor before spawning this loop
	}
	auto &acceptor = state->acceptor.value();
	for (;;) {
		auto socket = std::make_shared<socket_type>(state->strand);
		auto [accept_error] = co_await acceptor.async_accept(
		    *socket, boost::asio::as_tuple(boost::asio::use_awaitable));
		if (accept_error) {
			co_return; // operation_aborted: stop_accept() closed the acceptor
		}
		// SO_PEERCRED is a non-blocking getsockopt; the uid -> name lookup may block (NSS) and
		// runs on a worker strand (doc 05).
		auto peer = query_peer_credentials(*socket);
		peer.user_name = co_await resolve_user_name(state->worker, peer.uid);
		spawn_connection(state, std::move(socket), std::move(peer));
	}
}

} // namespace

ipc_server::ipc_server(boost::asio::any_io_executor control_strand,
                       boost::asio::any_io_executor worker,
                       std::reference_wrapper<component_manager> manager,
                       std::filesystem::path socket_path, std::filesystem::path config_path,
                       std::function<void()> on_shutdown)
    : state_(std::make_shared<detail::ipc_server_state>(detail::ipc_server_state{
          .strand = std::move(control_strand),
          .manager = manager,
          .socket_path = std::move(socket_path),
          .worker = std::move(worker),
          .commands =
              make_ipc_commands(manager, std::move(config_path), std::chrono::steady_clock::now()),
          .on_shutdown = std::move(on_shutdown),
          .acceptor = std::nullopt,
          .connections = {},
          .active_connections = 0,
          .close_waiters = {},
          .draining = false,
          .started_at = std::chrono::steady_clock::now(),
          .audit_logger = make_audit_logger(),
      })) {}

ipc_server::~ipc_server() = default;

std::expected<void, std::string> ipc_server::start() {
	namespace fs = std::filesystem;
	std::error_code fs_error;
	const boost::asio::local::stream_protocol::endpoint endpoint(state_->socket_path.string());
	// A stale socket file would make bind() fail with EADDRINUSE: remove it, but only when it
	// is a real socket AND not served by a live daemon — never follow or delete through a
	// symlink. The socket path comes from the root-owned config file [core] section, the same
	// trust boundary as the plugin path (doc 02), so this is not an attacker-controlled path.
	// no-dd-sa:datadog/cpp-pathtraversal
	const bool path_exists = fs::exists(state_->socket_path, fs_error);
	if (path_exists) {
		// no-dd-sa:datadog/cpp-pathtraversal
		const bool path_is_symlink = fs::is_symlink(state_->socket_path, fs_error);
		// no-dd-sa:datadog/cpp-pathtraversal
		const bool path_is_socket = fs::is_socket(state_->socket_path, fs_error);
		if (path_is_symlink || !path_is_socket) {
			return std::unexpected("socket path exists and is not a socket: " +
			                       state_->socket_path.string());
		}
		// Probe the existing socket: a successful connect means a LIVE daemon answers on it —
		// refuse to start instead of unlinking a live control socket (doc 07). A failed connect
		// (ECONNREFUSED) means the socket is stale. The probe runs once at startup, before the
		// accept loop; a Unix-domain connect completes or fails immediately.
		{
			boost::asio::local::stream_protocol::socket probe(state_->strand);
			boost::system::error_code probe_error;
			const auto probe_result = probe.connect(endpoint, probe_error);
			(void)probe_result;
			if (!probe_error) {
				return std::unexpected("socket '" + state_->socket_path.string() +
				                       "' is already served by a live daemon");
			}
		}
		// no-dd-sa:datadog/cpp-pathtraversal
		fs::remove(state_->socket_path, fs_error);
		if (fs_error) {
			return std::unexpected("cannot remove stale socket '" + state_->socket_path.string() +
			                       "': " + fs_error.message());
		}
	}
	fs_error.clear();
	if (state_->socket_path.has_parent_path()) {
		// Best effort: when it fails, bind() below reports the real error.
		// no-dd-sa:datadog/cpp-pathtraversal
		fs::create_directories(state_->socket_path.parent_path(), fs_error);
		fs_error.clear();
	}
	// emplace returns the engaged acceptor directly (no unchecked optional access).
	auto &acceptor = state_->acceptor.emplace(state_->strand);
	boost::system::error_code asio_error;
	if (acceptor.open(endpoint.protocol(), asio_error)) {
		return std::unexpected("cannot open control socket: " + asio_error.message());
	}
	if (acceptor.bind(endpoint, asio_error)) {
		return std::unexpected("cannot bind control socket '" + state_->socket_path.string() +
		                       "': " + asio_error.message());
	}
	if (acceptor.listen(boost::asio::socket_base::max_listen_connections, asio_error)) {
		return std::unexpected("cannot listen on control socket: " + asio_error.message());
	}
	// Socket file permissions 0660: owner root, group datadog — the only authorization layer
	// (doc 07). replace: exactly these bits, regardless of the umask at bind time.
	// no-dd-sa:datadog/cpp-pathtraversal
	fs::permissions(state_->socket_path,
	                fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
	                    fs::perms::group_write,
	                fs::perm_options::replace, fs_error);
	if (fs_error) {
		return std::unexpected("cannot set permissions on control socket: " + fs_error.message());
	}
	// The mode alone does not set the group: when the daemon's primary group is not `datadog`
	// (e.g. started manually as root:root), chown the socket to group `datadog` so that group
	// members can use datadogctl (doc 07).
	set_socket_group(state_->socket_path);
	// NOLINTNEXTLINE(misc-include-cleaner) — co_spawn is macro-declared, unmappable
	boost::asio::co_spawn(state_->strand, accept_loop(state_),
	                      [state = state_](const std::exception_ptr &spawn_error) mutable {
		                      if (spawn_error != nullptr) {
			                      try {
				                      std::rethrow_exception(spawn_error);
			                      } catch (const std::exception &what) {
				                      BOOST_LOG_SEV(core_log(), severity::error)
				                          << "ipc accept loop failed: " << what.what();
			                      }
		                      }
	                      });
	return {};
}

void ipc_server::stop_accept() noexcept {
	// operator-> on the optional cannot throw; the has_value() guard keeps the access checked.
	if (state_->acceptor.has_value() && state_->acceptor->is_open()) {
		boost::system::error_code asio_error;
		const auto close_result = state_->acceptor->close(asio_error);
		(void)close_result; // the acceptor is being torn down; the error is irrelevant here
	}
	// No new connections once the acceptor is closed; unlinking the path does not affect
	// already-established connections (doc 07). Same trust boundary as start() (doc 02).
	std::error_code fs_error;
	// no-dd-sa:datadog/cpp-pathtraversal
	std::filesystem::remove(state_->socket_path, fs_error);
}

void ipc_server::close_connections() noexcept {
	for (const auto &connection : state_->connections) {
		boost::system::error_code asio_error;
		// Pending reads complete with operation_aborted, on the strand.
		const auto close_result = connection->close(asio_error);
		(void)close_result; // the connection is being torn down; the error is irrelevant here
	}
}

auto ipc_server::wait_connections_closed() -> boost::asio::awaitable<void> {
	while (state_->active_connections != 0) {
		const auto signal = std::make_shared<boost::asio::cancellation_signal>();
		const auto woken = std::make_shared<std::atomic<bool>>(false);
		state_->close_waiters.emplace_back([signal, woken] {
			signal->emit(boost::asio::cancellation_type::all);
			woken->store(true, std::memory_order_release);
		});
		co_await detail::wait_until(state_->strand, signal, woken);
	}
}

void ipc_server::set_draining() noexcept { state_->draining = true; }

bool ipc_server::draining() const noexcept { return state_->draining; }

std::chrono::steady_clock::time_point ipc_server::started_at() const noexcept {
	return state_->started_at;
}

const std::filesystem::path &ipc_server::socket_path() const noexcept {
	return state_->socket_path;
}

} // namespace datadog
