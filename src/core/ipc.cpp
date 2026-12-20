// src/core/ipc.cpp — protocol layer of include/datadog/ipc.hpp (doc 07): JSON-lines
// request/response (de)serialization, the command registry, the [core] socket path and the
// SO_PEERCRED audit credentials.

#include <datadog/ipc.hpp>

#include <datadog/config.hpp>

#include <boost/asio/local/stream_protocol.hpp>
#include <boost/json/array.hpp>
#include <boost/json/object.hpp>
#include <boost/json/parse.hpp>
#include <boost/json/serialize.hpp>
#include <boost/system/detail/error_code.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

// SO_PEERCRED / struct ucred / getsockopt / socklen_t: on glibc these come from the bits/
// headers behind <sys/socket.h>, which misc-include-cleaner cannot map — the include and the
// two usage lines carry a local, justified NOLINT (same pattern as <signal.h>/<unistd.h>
// elsewhere in the project; the headers themselves are the canonical public homes).
// NOLINTNEXTLINE(modernize-deprecated-headers,hicpp-deprecated-headers,misc-include-cleaner)
#include <sys/socket.h>
// getpwuid_r / struct passwd: public C header, same deprecated-headers category as above.
// NOLINTNEXTLINE(modernize-deprecated-headers,hicpp-deprecated-headers)
#include <pwd.h>

namespace datadog {

std::expected<std::filesystem::path, std::string>
socket_path_from_params(const config_params &core) {
	const auto found =
	    std::ranges::find_if(core, [](const auto &entry) { return entry.first == "socket"; });
	if (found == core.end()) {
		return std::filesystem::path{std::string(kDefaultSocketPath)};
	}
	if (!std::holds_alternative<std::string>(found->second)) {
		return std::unexpected("core: key 'socket': expected a string");
	}
	return std::filesystem::path{std::get<std::string>(found->second)};
}

boost::json::value to_json(const ipc_error &error) {
	boost::json::object result;
	result.emplace("code", error.code);
	result.emplace("message", error.message);
	return result;
}

namespace {

[[nodiscard]] ipc_error bad_request(std::string message) {
	return ipc_error{.code = "bad_request", .message = std::move(message)};
}

/// Reads the mandatory "id" field (integer, non-negative) of a request/response object.
[[nodiscard]] std::expected<std::uint64_t, ipc_error>
parse_id_field(const boost::json::object &object) {
	const auto *id_value = object.if_contains("id");
	if (id_value == nullptr) {
		return std::uint64_t{0};
	}
	if (id_value->is_int64()) {
		const auto signed_id = id_value->as_int64();
		if (signed_id < 0) {
			return std::unexpected(bad_request("'id' must not be negative"));
		}
		return static_cast<std::uint64_t>(signed_id);
	}
	if (id_value->is_uint64()) {
		return id_value->as_uint64();
	}
	return std::unexpected(bad_request("'id' must be an integer"));
}

/// Parses the "error" object of a response line into an ipc_error.
[[nodiscard]] ipc_error parse_error_field(const boost::json::value &error_value) {
	ipc_error parsed_error;
	if (!error_value.is_object()) {
		return parsed_error;
	}
	const auto &error_object = error_value.as_object();
	if (const auto *code = error_object.if_contains("code"); code != nullptr && code->is_string()) {
		parsed_error.code = std::string(code->as_string());
	}
	if (const auto *message = error_object.if_contains("message");
	    message != nullptr && message->is_string()) {
		parsed_error.message = std::string(message->as_string());
	}
	return parsed_error;
}

} // namespace

std::expected<ipc_request, ipc_error> parse_request(std::string_view line) {
	boost::system::error_code parse_ec;
	const auto parsed = boost::json::parse(line, parse_ec);
	if (parse_ec) {
		return std::unexpected(bad_request("invalid JSON: " + parse_ec.message()));
	}
	if (!parsed.is_object()) {
		return std::unexpected(bad_request("request must be a JSON object"));
	}
	const auto &object = parsed.as_object();
	ipc_request request;
	const auto request_id = parse_id_field(object);
	if (!request_id) {
		return std::unexpected(request_id.error());
	}
	request.id = *request_id;
	const auto *cmd = object.if_contains("cmd");
	if (cmd == nullptr || !cmd->is_string()) {
		return std::unexpected(bad_request("missing or non-string 'cmd'"));
	}
	request.cmd = std::string(cmd->as_string());
	if (const auto *args = object.if_contains("args")) {
		if (!args->is_object()) {
			return std::unexpected(bad_request("'args' must be an object"));
		}
		request.args = *args;
	} else {
		request.args = boost::json::object{};
	}
	return request;
}

boost::json::value to_json(const ipc_request &request) {
	boost::json::object result;
	result.emplace("id", request.id);
	result.emplace("cmd", request.cmd);
	result.emplace("args", request.args);
	return result;
}

std::string serialize_request(const ipc_request &request) {
	return boost::json::serialize(to_json(request));
}

boost::json::value to_json(const ipc_response &response) {
	boost::json::object result;
	result.emplace("id", response.id);
	result.emplace("ok", response.ok);
	if (response.ok) {
		result.emplace("result", response.result);
	} else if (response.error) {
		result.emplace("error", to_json(response.error.value()));
	}
	return result;
}

std::string serialize_response(const ipc_response &response) {
	return boost::json::serialize(to_json(response));
}

std::expected<ipc_response, ipc_error> parse_response(std::string_view line) {
	boost::system::error_code parse_ec;
	const auto parsed = boost::json::parse(line, parse_ec);
	if (parse_ec) {
		return std::unexpected(
		    ipc_error{.code = "bad_response", .message = "invalid JSON: " + parse_ec.message()});
	}
	if (!parsed.is_object()) {
		return std::unexpected(
		    ipc_error{.code = "bad_response", .message = "response must be a JSON object"});
	}
	const auto &object = parsed.as_object();
	ipc_response response;
	const auto response_id = parse_id_field(object);
	if (!response_id) {
		return std::unexpected(
		    ipc_error{.code = "bad_response", .message = response_id.error().message});
	}
	response.id = *response_id;
	const auto *ok_value = object.if_contains("ok");
	if (ok_value == nullptr || !ok_value->is_bool()) {
		return std::unexpected(
		    ipc_error{.code = "bad_response", .message = "missing or non-boolean 'ok'"});
	}
	response.ok = ok_value->as_bool();
	if (response.ok) {
		if (const auto *result = object.if_contains("result")) {
			response.result = *result;
		}
		return response;
	}
	const auto *error_value = object.if_contains("error");
	if (error_value == nullptr) {
		return std::unexpected(
		    ipc_error{.code = "bad_response", .message = "missing 'error' object"});
	}
	response.error = parse_error_field(*error_value);
	return response;
}

command::~command() = default;

bool command_registry::add(command_ptr cmd) {
	if (cmd == nullptr || cmd->name().empty()) {
		return false;
	}
	return commands_.emplace(std::string(cmd->name()), std::move(cmd)).second;
}

std::optional<std::reference_wrapper<const command>>
command_registry::find(std::string_view name) const noexcept {
	const auto found = commands_.find(name);
	if (found == commands_.end()) {
		return std::nullopt;
	}
	return std::cref(*found->second);
}

std::vector<std::string> command_registry::names() const {
	std::vector<std::string> result;
	result.reserve(commands_.size());
	for (const auto &[name, cmd] : commands_) {
		result.push_back(name);
	}
	return result;
}

peer_credentials
query_peer_credentials(boost::asio::local::stream_protocol::socket &socket) noexcept {
	peer_credentials peer;
#ifdef __linux__
	struct ucred credentials{};
	// NOLINTNEXTLINE(misc-include-cleaner) — socklen_t comes from glibc bits/ headers
	socklen_t length = sizeof(credentials);
	const int getsockopt_result =
	    // NOLINTNEXTLINE(misc-include-cleaner) — SOL_SOCKET/SO_PEERCRED: glibc bits/ mapping
	    ::getsockopt(socket.native_handle(), SOL_SOCKET, SO_PEERCRED, &credentials, &length);
	if (getsockopt_result == 0) {
		peer.pid = static_cast<std::uint32_t>(credentials.pid);
		peer.uid = static_cast<std::uint32_t>(credentials.uid);
		peer.gid = static_cast<std::uint32_t>(credentials.gid);
	}
#else
	(void)socket;
#endif
	return peer;
}

std::string lookup_user_name(std::uint32_t uid) noexcept {
#ifdef __linux__
	constexpr std::size_t kPasswdBufferSize = 4096;
	std::array<char, kPasswdBufferSize> buffer{};
	struct passwd entry{};
	// POSIX getpwuid_r takes a non-const struct passwd** out-parameter; only
	// resolved->pw_name is read, never written.
	// NOLINTNEXTLINE(misc-const-correctness)
	struct passwd *resolved = nullptr;
	// NOLINTNEXTLINE(misc-include-cleaner) — uid_t comes from glibc bits/ headers, unmappable
	const auto uid_value = static_cast<uid_t>(uid);
	const auto getpwuid_result =
	    ::getpwuid_r(uid_value, &entry, buffer.data(), buffer.size(), &resolved);
	if (getpwuid_result == 0 && resolved != nullptr && resolved->pw_name != nullptr) {
		return resolved->pw_name;
	}
#endif
	(void)uid;
	return {};
}

} // namespace datadog
