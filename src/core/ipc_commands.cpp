// src/core/ipc_commands.cpp — the ten standard commands of doc 07 (Command pattern), all
// executing on the control strand and delegating to the component manager (doc 06).

#include <datadog/ipc.hpp>

#include <datadog/component_manager.hpp>
#include <datadog/config.hpp>
#include <datadog/config_grammar.hpp>
#include <datadog/core.hpp>
#include <datadog/logging.hpp>

#include <boost/asio/awaitable.hpp>
#include <boost/json/array.hpp>
#include <boost/json/object.hpp>

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace datadog {

namespace {

[[nodiscard]] ipc_error bad_request(std::string message) {
	return ipc_error{.code = "bad_request", .message = std::move(message)};
}

/// Reads a mandatory string argument from the request's args object (doc 07).
[[nodiscard]] std::expected<std::string, ipc_error> arg_string(const boost::json::value &args,
                                                               std::string_view key) {
	if (!args.is_object()) {
		return std::unexpected(bad_request("args must be an object"));
	}
	const auto *found = args.as_object().if_contains(key);
	if (found == nullptr) {
		return std::unexpected(bad_request("missing argument '" + std::string(key) + "'"));
	}
	if (!found->is_string()) {
		return std::unexpected(bad_request("argument '" + std::string(key) + "' must be a string"));
	}
	return std::string(found->as_string());
}

/// Maps a manager error to its wire form: the manager_error_code name as the code (doc 06/07).
[[nodiscard]] ipc_error manager_to_ipc_error(const manager_error &error) {
	return ipc_error{.code = std::string(to_string(error.code)), .message = error.message};
}

[[nodiscard]] boost::json::value schema_to_json(const config_schema &schema) {
	boost::json::array fields;
	for (const auto &field : schema.fields) {
		boost::json::object entry;
		entry.emplace("name", field.name);
		entry.emplace("type", std::string(to_string(field.type)));
		entry.emplace("default", to_json(field.default_value));
		fields.push_back(std::move(entry));
	}
	boost::json::object result;
	result.emplace("struct", schema.struct_name);
	result.emplace("fields", std::move(fields));
	return boost::json::value{std::move(result)};
}

[[nodiscard]] boost::json::value report_to_json(const reconcile_report &report) {
	const auto string_array = [](const std::vector<std::string> &items) {
		boost::json::array result;
		for (const auto &item : items) {
			result.emplace_back(item);
		}
		return result;
	};
	boost::json::array errors;
	for (const auto &error : report.errors) {
		boost::json::object entry;
		entry.emplace("component", error.component_name);
		entry.emplace("message", error.message);
		errors.push_back(std::move(entry));
	}
	boost::json::object result;
	result.emplace("created", string_array(report.created));
	result.emplace("updated", string_array(report.updated));
	result.emplace("removed", string_array(report.removed));
	result.emplace("errors", std::move(errors));
	return boost::json::value{std::move(result)};
}

/// Base of the standard commands: holds the manager (doc 06). The registry (owned by the
/// ipc_server) outlives every execution, so the reference stays valid.
class manager_command : public command {
  public:
	explicit manager_command(std::reference_wrapper<component_manager> manager)
	    : manager_(manager) {}

  protected:
	[[nodiscard]] component_manager &manager() const noexcept { return manager_.get(); }

  private:
	std::reference_wrapper<component_manager> manager_;
};

class list_command final : public manager_command {
  public:
	using manager_command::manager_command;
	[[nodiscard]] std::string_view name() const noexcept override { return "list"; }
	[[nodiscard]] effect kind() const noexcept override { return effect::read_only; }
	auto execute([[maybe_unused]] boost::json::value args) const
	    -> boost::asio::awaitable<std::expected<boost::json::value, ipc_error>> override {
		boost::json::array rows;
		for (const auto &info : manager().list()) {
			boost::json::object row;
			row.emplace("component", info.component_name);
			row.emplace("plugin", info.plugin_name);
			row.emplace("state", std::string(to_string(info.state)));
			rows.push_back(std::move(row));
		}
		co_return boost::json::value{std::move(rows)};
	}
};

class status_command final : public manager_command {
  public:
	status_command(std::reference_wrapper<component_manager> manager,
	               std::chrono::steady_clock::time_point started_at)
	    : manager_command(manager), started_at_(started_at) {}
	[[nodiscard]] std::string_view name() const noexcept override { return "status"; }
	[[nodiscard]] effect kind() const noexcept override { return effect::read_only; }
	auto execute([[maybe_unused]] boost::json::value args) const
	    -> boost::asio::awaitable<std::expected<boost::json::value, ipc_error>> override {
		boost::json::object result;
		result.emplace("version", std::string(core_version()));
		result.emplace(
		    "uptime_seconds",
		    std::chrono::duration<double>(std::chrono::steady_clock::now() - started_at_).count());
		result.emplace("components", static_cast<std::uint64_t>(manager().component_count()));
		result.emplace("plugins", static_cast<std::uint64_t>(manager().loaded_plugin_count()));
		result.emplace("dropped_logs", dropped_log_count());
		co_return boost::json::value{std::move(result)};
	}

  private:
	std::chrono::steady_clock::time_point started_at_;
};

class schema_command final : public manager_command {
  public:
	using manager_command::manager_command;
	[[nodiscard]] std::string_view name() const noexcept override { return "schema"; }
	[[nodiscard]] effect kind() const noexcept override { return effect::read_only; }
	auto execute([[maybe_unused]] boost::json::value args) const
	    -> boost::asio::awaitable<std::expected<boost::json::value, ipc_error>> override {
		auto plugin = arg_string(args, "plugin");
		if (!plugin) {
			co_return std::unexpected(plugin.error());
		}
		// Synchronous (doc 06): may load the plugin on demand, a bounded, documented trade-off.
		// The plugin string is caller-controlled, but the plugin DIRECTORY is the trust boundary
		// of the design (doc 02): every candidate path is trust-checked there (non-symlink,
		// root/euid-owned, not group/other-writable) and the IPC socket itself is authorized via
		// perms 0660 + SO_PEERCRED audit (doc 07). Signature verification is out of scope for
		// locally-installed, root-owned plugins (same as component_manager.cpp, doc 02).
		// no-dd-sa:datadog/cpp-supplychain
		const auto schema = manager().schema(*plugin);
		if (!schema) {
			co_return std::unexpected(manager_to_ipc_error(schema.error()));
		}
		co_return schema_to_json(*schema);
	}
};

class dump_command final : public manager_command {
  public:
	using manager_command::manager_command;
	[[nodiscard]] std::string_view name() const noexcept override { return "dump"; }
	[[nodiscard]] effect kind() const noexcept override { return effect::read_only; }
	auto execute([[maybe_unused]] boost::json::value args) const
	    -> boost::asio::awaitable<std::expected<boost::json::value, ipc_error>> override {
		// The owned name lives in the coroutine frame, so the string_view stays valid.
		std::optional<std::string> name;
		if (args.is_object() && args.as_object().contains("component")) {
			auto parsed = arg_string(args, "component");
			if (!parsed) {
				co_return std::unexpected(parsed.error());
			}
			name = std::move(*parsed);
		}
		std::optional<std::string_view> component;
		if (name) {
			component = *name;
		}
		auto dumped = manager().dump(component);
		if (!dumped) {
			co_return std::unexpected(manager_to_ipc_error(dumped.error()));
		}
		co_return std::move(*dumped);
	}
};

class get_command final : public manager_command {
  public:
	using manager_command::manager_command;
	[[nodiscard]] std::string_view name() const noexcept override { return "get"; }
	[[nodiscard]] effect kind() const noexcept override { return effect::read_only; }
	auto execute([[maybe_unused]] boost::json::value args) const
	    -> boost::asio::awaitable<std::expected<boost::json::value, ipc_error>> override {
		auto component = arg_string(args, "component");
		if (!component) {
			co_return std::unexpected(component.error());
		}
		const auto key = arg_string(args, "key");
		if (!key) {
			co_return std::unexpected(key.error());
		}
		const auto value = manager().get_param(param_address{.component = *component, .key = *key});
		if (!value) {
			co_return std::unexpected(manager_to_ipc_error(value.error()));
		}
		co_return to_json(*value);
	}
};

class set_command final : public manager_command {
  public:
	using manager_command::manager_command;
	[[nodiscard]] std::string_view name() const noexcept override { return "set"; }
	[[nodiscard]] effect kind() const noexcept override { return effect::mutating; }
	auto execute([[maybe_unused]] boost::json::value args) const
	    -> boost::asio::awaitable<std::expected<boost::json::value, ipc_error>> override {
		auto component = arg_string(args, "component");
		if (!component) {
			co_return std::unexpected(component.error());
		}
		const auto key = arg_string(args, "key");
		if (!key) {
			co_return std::unexpected(key.error());
		}
		// The value stays a string on the wire and is parsed with the doc-03 value grammar
		// inside set_param, so `20s`, `https://…`, `true`, `42` are typed correctly (doc 07).
		auto value = arg_string(args, "value");
		if (!value) {
			co_return std::unexpected(value.error());
		}
		const auto applied = co_await manager().set_param(
		    param_address{.component = *component, .key = *key}, std::move(*value));
		if (!applied) {
			co_return std::unexpected(manager_to_ipc_error(applied.error()));
		}
		co_return boost::json::value{nullptr};
	}
};

class load_command final : public manager_command {
  public:
	using manager_command::manager_command;
	[[nodiscard]] std::string_view name() const noexcept override { return "load"; }
	[[nodiscard]] effect kind() const noexcept override { return effect::mutating; }
	auto execute([[maybe_unused]] boost::json::value args) const
	    -> boost::asio::awaitable<std::expected<boost::json::value, ipc_error>> override {
		auto plugin = arg_string(args, "plugin");
		if (!plugin) {
			co_return std::unexpected(plugin.error());
		}
		std::optional<std::string> explicit_name;
		if (args.is_object() && args.as_object().contains("name")) {
			auto name = arg_string(args, "name");
			if (!name) {
				co_return std::unexpected(name.error());
			}
			explicit_name = std::move(*name);
		}
		config_params params;
		if (args.is_object() && args.as_object().contains("params")) {
			const auto *params_value = args.as_object().if_contains("params");
			if (!params_value->is_object()) {
				co_return std::unexpected(bad_request("'params' must be an object"));
			}
			for (const auto &[key, value] : params_value->as_object()) {
				// Params values are strings on the wire, parsed with the doc-03 value grammar
				// (doc 07), so they are typed exactly like config-file values.
				if (!value.is_string()) {
					co_return std::unexpected(
					    bad_request("params values must be strings (parsed as config values)"));
				}
				auto parsed = parse_value(value.as_string());
				if (!parsed) {
					co_return std::unexpected(ipc_error{
					    .code = "invalid_value",
					    .message = "params." + std::string(key) + ": " + to_string(parsed.error()),
					});
				}
				params.emplace_back(std::string(key), std::move(*parsed));
			}
		}
		// See schema_command above: the plugin directory is the trust boundary (doc 02), the
		// IPC socket is authorized via perms 0660 + SO_PEERCRED audit (doc 07).
		// no-dd-sa:datadog/cpp-supplychain
		auto created = co_await manager().load_component(std::move(*plugin), std::move(params),
		                                                 std::move(explicit_name));
		if (!created) {
			co_return std::unexpected(manager_to_ipc_error(created.error()));
		}
		boost::json::object result;
		result.emplace("component", *created);
		co_return boost::json::value{std::move(result)};
	}
};

class unload_command final : public manager_command {
  public:
	using manager_command::manager_command;
	[[nodiscard]] std::string_view name() const noexcept override { return "unload"; }
	[[nodiscard]] effect kind() const noexcept override { return effect::mutating; }
	auto execute([[maybe_unused]] boost::json::value args) const
	    -> boost::asio::awaitable<std::expected<boost::json::value, ipc_error>> override {
		auto component = arg_string(args, "component");
		if (!component) {
			co_return std::unexpected(component.error());
		}
		const auto removed = co_await manager().unload_component(std::move(*component));
		if (!removed) {
			co_return std::unexpected(manager_to_ipc_error(removed.error()));
		}
		co_return boost::json::value{nullptr};
	}
};

class reload_command final : public manager_command {
  public:
	reload_command(std::reference_wrapper<component_manager> manager,
	               std::filesystem::path config_path)
	    : manager_command(manager), config_path_(std::move(config_path)) {}
	[[nodiscard]] std::string_view name() const noexcept override { return "reload"; }
	[[nodiscard]] effect kind() const noexcept override { return effect::mutating; }
	auto execute([[maybe_unused]] boost::json::value args) const
	    -> boost::asio::awaitable<std::expected<boost::json::value, ipc_error>> override {
		// Same path as SIGUSR1 (doc 05): atomic with respect to parse errors (doc 06).
		const auto report = co_await manager().load_config_file(config_path_);
		if (!report) {
			co_return std::unexpected(
			    ipc_error{.code = "invalid_config", .message = to_string(report.error())});
		}
		co_return report_to_json(*report);
	}

  private:
	std::filesystem::path config_path_;
};

class shutdown_command final : public manager_command {
  public:
	using manager_command::manager_command;
	[[nodiscard]] std::string_view name() const noexcept override { return "shutdown"; }
	[[nodiscard]] effect kind() const noexcept override { return effect::shutdown; }
	auto execute([[maybe_unused]] boost::json::value args) const
	    -> boost::asio::awaitable<std::expected<boost::json::value, ipc_error>> override {
		// The server sets draining synchronously before this runs and posts on_shutdown after
		// the response has been written (doc 05 shutdown sequence).
		co_return boost::json::value{nullptr};
	}
};

} // namespace

command_registry make_ipc_commands(std::reference_wrapper<component_manager> manager,
                                   std::filesystem::path config_path,
                                   std::chrono::steady_clock::time_point started_at) {
	command_registry registry;
	registry.add(std::make_shared<list_command>(manager));
	registry.add(std::make_shared<status_command>(manager, started_at));
	registry.add(std::make_shared<schema_command>(manager));
	registry.add(std::make_shared<dump_command>(manager));
	registry.add(std::make_shared<get_command>(manager));
	registry.add(std::make_shared<set_command>(manager));
	registry.add(std::make_shared<load_command>(manager));
	registry.add(std::make_shared<unload_command>(manager));
	registry.add(std::make_shared<reload_command>(manager, std::move(config_path)));
	registry.add(std::make_shared<shutdown_command>(manager));
	return registry;
}

} // namespace datadog
