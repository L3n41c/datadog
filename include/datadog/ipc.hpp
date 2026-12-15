// include/datadog/ipc.hpp
// IPC control plane (doc 07): newline-delimited JSON requests/responses over a Unix stream
// socket, a Command-pattern registry, the server (one coroutine per connection on the control
// strand, SO_PEERCRED audit logging) and the client used by datadogctl.

#pragma once

#include <datadog/api.hpp>
#include <datadog/component_manager.hpp>
#include <datadog/config.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/json/value.hpp>

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace datadog {

/// Default control socket path when the [core] socket key is absent (doc 03, doc 07).
inline constexpr std::string_view kDefaultSocketPath = "/run/datadog/datadog.sock";

/// Extracts the [core] socket path (doc 03) with the default above. Error when the key is
/// present but not a string.
[[nodiscard]] DATADOG_API std::expected<std::filesystem::path, std::string>
socket_path_from_params(const config_params &core);

/// A protocol-level error: the wire "code" plus a human-readable message (doc 07). Codes:
/// "bad_request" (malformed request line), "bad_response" (client side, malformed response
/// line), "unknown_command", "shutting_down" (draining, doc 05), "io_error" (client-side
/// transport), "internal", the manager_error_code names (doc 06), "invalid_value" (load params)
/// and "invalid_config" (reload parse error).
struct ipc_error {
	std::string code;
	std::string message;
};

[[nodiscard]] DATADOG_API boost::json::value to_json(const ipc_error &error);

/// One JSON-lines request (doc 07): {"id": 1, "cmd": "set", "args": {...}}. `args` is always an
/// object (empty when absent in the request).
struct ipc_request {
	std::uint64_t id = 0;
	std::string cmd;
	boost::json::value args;
};

/// Parses one request line. Malformed JSON, a missing/non-string "cmd" or a non-object "args"
/// are "bad_request" errors.
[[nodiscard]] DATADOG_API std::expected<ipc_request, ipc_error>
parse_request(std::string_view line);

[[nodiscard]] DATADOG_API boost::json::value to_json(const ipc_request &request);

/// Single-line JSON of a request (client side), without the trailing newline.
[[nodiscard]] DATADOG_API std::string serialize_request(const ipc_request &request);

/// One JSON-lines response (doc 07): {"id": 1, "ok": true, "result": ...} or
/// {"id": 1, "ok": false, "error": {"code": ..., "message": ...}}.
struct ipc_response {
	std::uint64_t id = 0;
	bool ok = false;
	boost::json::value result;      ///< valid when ok
	std::optional<ipc_error> error; ///< set when !ok
};

[[nodiscard]] DATADOG_API boost::json::value to_json(const ipc_response &response);

/// Single-line JSON of a response (server side), without the trailing newline (doc 07).
[[nodiscard]] DATADOG_API std::string serialize_response(const ipc_response &response);

/// Parses one response line (client side).
[[nodiscard]] DATADOG_API std::expected<ipc_response, ipc_error>
parse_response(std::string_view line);

/// Command pattern (doc 07): one object per command, executed on the control strand, delegating
/// to the component manager (doc 06).
class DATADOG_API command {
  public:
	/// Lifecycle effect of the command. While the daemon drains (doc 05), non-read-only
	/// commands are rejected with "shutting_down"; read-only ones stay available until the
	/// control io_context stops (doc 07).
	enum class effect : std::uint8_t { read_only, mutating, shutdown };

	virtual ~command() = 0;

	// Polymorphic base: not copyable nor movable (same rule as component, doc 02).
	command() = default;
	command(const command &) = delete;
	command &operator=(const command &) = delete;
	command(command &&) = delete;
	command &operator=(command &&) = delete;

	[[nodiscard]] virtual std::string_view name() const noexcept = 0;
	[[nodiscard]] virtual effect kind() const noexcept = 0;
	/// Executes on the control strand; the value becomes the response's "result", the error the
	/// response's "error". The args are taken BY VALUE: coroutine parameters are copied into the
	/// coroutine frame, and a reference parameter would dangle if the caller's value died while
	/// the frame is suspended. Const: commands are shared through shared_ptr<const command>; the
	/// manager they delegate to is reached through a reference_wrapper, so constness of the
	/// command object does not prevent mutation of the daemon state.
	[[nodiscard]] virtual auto execute(boost::json::value args) const
	    -> boost::asio::awaitable<std::expected<boost::json::value, ipc_error>> = 0;
};

using command_ptr = std::shared_ptr<const command>;

/// Command name -> command object (doc 07). Control strand only.
class DATADOG_API command_registry {
  public:
	/// Registers a command; false (and no insertion) when the name is empty or already taken.
	bool add(command_ptr cmd);
	/// Lookup: empty when the name is unknown. A reference_wrapper, not a raw pointer
	/// (AGENTS.md: no raw pointers outside C API boundaries).
	[[nodiscard]] std::optional<std::reference_wrapper<const command>>
	find(std::string_view name) const noexcept;
	[[nodiscard]] std::vector<std::string> names() const;

  private:
	std::map<std::string, command_ptr, std::less<>> commands_;
};

/// SO_PEERCRED credentials of one accepted connection (doc 07 audit): pid/uid/gid from
/// getsockopt(SOL_SOCKET, SO_PEERCRED) plus the uid resolved to a user name (getpwuid_r, empty
/// when unresolved).
struct peer_credentials {
	std::uint32_t pid = 0;
	std::uint32_t uid = 0;
	std::uint32_t gid = 0;
	std::string user_name;
};

/// Reads the numeric peer credentials of an accepted Unix socket (Linux; zeros elsewhere).
/// Non-blocking (getsockopt SO_PEERCRED only); non-const: Asio's native_handle() is not
/// const-qualified. The user name is resolved separately by lookup_user_name().
[[nodiscard]] DATADOG_API peer_credentials
query_peer_credentials(boost::asio::local::stream_protocol::socket &socket) noexcept;

/// Resolves a uid to a user name via getpwuid_r (empty when unresolved). BLOCKING on
/// network-backed NSS: call from a worker executor, never from the control strand (doc 05).
[[nodiscard]] DATADOG_API std::string lookup_user_name(std::uint32_t uid) noexcept;

/// Builds the ten standard commands of doc 07 (list, status, schema, dump, get, set, load,
/// unload, reload, shutdown), delegating to `manager`. `config_path` feeds `reload`;
/// `started_at` feeds the `status` uptime. Control strand only once executing.
[[nodiscard]] DATADOG_API command_registry make_ipc_commands(
    std::reference_wrapper<component_manager> manager, std::filesystem::path config_path,
    std::chrono::steady_clock::time_point started_at);

namespace detail {

/// Shared state of one ipc_server, held through shared_ptr by the server AND every connection
/// coroutine, so the state outlives all of them (doc 05 invariant 2). Internal to
/// libdatadog_core.so.
struct ipc_server_state;

} // namespace detail

/// The IPC server (doc 07): one Unix stream acceptor on the control strand, one co_spawn'd
/// coroutine per connection, SO_PEERCRED audit line per command. Every method is control-strand
/// only unless noted. Authorization is the socket file permissions alone (0660, doc 07).
class DATADOG_API ipc_server {
  public:
	/// `on_shutdown` is posted on the control strand after the `shutdown` command's response
	/// write has been attempted (whether it succeeded or not); the daemon runs its shutdown
	/// sequence there (doc 05). `worker` is a worker-pool strand used for the blocking
	/// getpwuid_r user-name lookup (doc 05: no blocking calls on the control strand).
	ipc_server(boost::asio::any_io_executor control_strand, boost::asio::any_io_executor worker,
	           std::reference_wrapper<component_manager> manager, std::filesystem::path socket_path,
	           std::filesystem::path config_path, std::function<void()> on_shutdown);
	/// Closes nothing by itself: destroy the server after the control io_context has stopped
	/// (or after stop_accept()), so no handler races with the destructor.
	~ipc_server();

	ipc_server(const ipc_server &) = delete;
	ipc_server &operator=(const ipc_server &) = delete;
	ipc_server(ipc_server &&) = delete;
	ipc_server &operator=(ipc_server &&) = delete;

	/// Binds + listens (socket file permissions 0660 and group `datadog` when possible, doc 07),
	/// and starts the accept loop. An existing socket file is probed first: if a live daemon
	/// answers on it, startup is refused; only a stale socket (connect fails) is removed — and
	/// only when it is a real socket, never a symlink.
	[[nodiscard]] std::expected<void, std::string> start();
	/// Closes the acceptor and unlinks the socket file: no new connections (doc 05 shutdown
	/// step 2). In-flight connections keep running.
	void stop_accept() noexcept;
	/// Closes every open connection socket: their read waits complete with operation_aborted.
	void close_connections() noexcept;
	/// Suspends until every accepted connection's coroutine has finished (call after
	/// close_connections()). Control strand only.
	auto wait_connections_closed() -> boost::asio::awaitable<void>;
	/// From now on, non-read-only commands are rejected with "shutting_down" (doc 05 step 1).
	void set_draining() noexcept;
	[[nodiscard]] bool draining() const noexcept;

	[[nodiscard]] std::chrono::steady_clock::time_point started_at() const noexcept;
	[[nodiscard]] const std::filesystem::path &socket_path() const noexcept;

  private:
	std::shared_ptr<detail::ipc_server_state> state_;
};

/// The IPC client used by datadogctl (doc 05, doc 07): connects to the control socket, sends
/// one request line, waits for one response line. The coroutine runs on the caller's executor.
class DATADOG_API ipc_client {
  public:
	ipc_client(boost::asio::any_io_executor executor, std::filesystem::path socket_path);

	/// Sends one request and waits for its response. Transport/parse failures come back as an
	/// "io_error"/"bad_response" ipc_error, never as an exception.
	[[nodiscard]] auto call(std::string cmd, boost::json::value args)
	    -> boost::asio::awaitable<std::expected<ipc_response, ipc_error>>;

  private:
	boost::asio::any_io_executor executor_;
	std::filesystem::path socket_path_;
	std::uint64_t next_id_ = 1;
};

} // namespace datadog
