// include/datadog/component_manager.hpp
// Component manager: the single generic engine that creates, updates and destroys components,
// used identically by the initial config load, SIGUSR1 reload and the IPC commands (doc 06).
// All mutating operations are coroutines that must be awaited on the control strand (doc 05);
// they are serialized through a FIFO operation queue (detail::operation_gate). Read-only
// queries are plain functions, also control-strand only.

#pragma once

#include <datadog/api.hpp>
#include <datadog/config.hpp>
#include <datadog/config_grammar.hpp>
#include <datadog/plugin_api.hpp>
#include <datadog/plugin_registry.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/json/value.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace datadog {

/// Execution state of a component (doc 06). Control strand only.
enum class component_state : std::uint8_t { running, stopping, stopped };

/// "running", "stopping", "stopped".
[[nodiscard]] DATADOG_API std::string_view to_string(component_state state) noexcept;

/// Persistent completion state of one component, shared by all lifecycle waiters (doc 06).
/// Asio channels do not broadcast, so the co_spawn completion handler (doc 05) stores the
/// result, sets state = stopped and invokes every registered waiter. Waiters hold a
/// shared_ptr to this struct, so its lifetime extends through the last waiter.
struct stop_state {
	component_state state = component_state::running; ///< control strand only
	// Removal ownership, tracked INDEPENDENTLY of the execution state: set synchronously on
	// the control strand by the operation that claims the removal; the completion handler
	// never touches it. Survives the stopping -> stopped transition.
	bool has_removal_owner = false; ///< control strand only
	/// Keeps the plugin .so mapped as long as this stop state is alive. Declared BEFORE
	/// `result` on purpose: members are destroyed in reverse declaration order, so the
	/// exception_ptr is destroyed first, while the plugin is still mapped — result may own an
	/// exception type implemented in the plugin .so, and destroying it after dlclose would jump
	/// into unmapped memory (doc 05 invariant 5).
	std::shared_ptr<const plugin_descriptor> plugin;
	std::exception_ptr result;                  ///< set once, at completion (nullptr = clean)
	std::vector<std::function<void()>> waiters; ///< control strand only
};

/// One live component (doc 06). Keyed by component_name in component_manager::components_.
struct component_entry {
	std::string component_name; ///< unique, from "name" or "<plugin>#<n>"
	std::string plugin_name;
	/// Keeps the .so refcounted (doc 02): the registry handle plus one per live component.
	std::shared_ptr<const plugin_descriptor> descriptor;
	/// The plugin's config schema at creation time: drives hot updates (schema defaults for
	/// keys absent from the new section, doc 03) without calling plugin code at reload time.
	config_schema schema;
	std::unique_ptr<component> object;
	boost::asio::any_io_executor strand; ///< the component's own strand (doc 05)
	// Shared ownership: the posted emission lambda (post_component_stop, doc 05) captures it
	// by value, so the signal stays alive until the posted emission has actually run, even if
	// this entry is erased first (e.g. run() completed spontaneously before the emission ran).
	std::shared_ptr<boost::asio::cancellation_signal> stop_signal =
	    std::make_shared<boost::asio::cancellation_signal>();
	std::shared_ptr<stop_state> stop = std::make_shared<stop_state>();
	std::uint64_t sequence = 0; ///< creation order, for the reverse-order shutdown sweep (doc 05)
};

/// Why a component_manager operation failed (doc 06; reported to the IPC caller, doc 07).
enum class manager_error_code : std::uint8_t {
	unknown_component,   ///< no component with this name
	unknown_plugin,      ///< the plugin could not be loaded (details in the message, doc 02)
	duplicate_component, ///< the component name is already taken
	invalid_config,      ///< the plugin factory rejected the parameters (schema validation)
	invalid_value,       ///< a value did not parse or did not convert to the field type
	unknown_key,         ///< no config field with this name
};

/// A manager operation error: machine-readable code + human-readable message.
struct manager_error {
	manager_error_code code;
	std::string message;
};

/// "unknown_component", "unknown_plugin", ...
[[nodiscard]] DATADOG_API std::string_view to_string(manager_error_code code) noexcept;

/// "unknown_component: no component named 'baz'"
[[nodiscard]] DATADOG_API std::string to_string(const manager_error &error);

/// One row of component_manager::list() (the IPC `list` command result, doc 07).
struct component_info {
	std::string component_name;
	std::string plugin_name;
	component_state state;
};

/// Address of one config parameter: component + key (doc 06). A struct rather than two
/// same-typed parameters so they cannot be swapped silently. The strings are OWNED: async
/// methods (set_param) copy this struct into their coroutine frame and suspend, so views
/// would dangle (doc 05).
struct param_address {
	std::string component;
	std::string key;
};

/// One per-component failure inside a reconcile (doc 06: only that component is skipped).
struct component_error {
	std::string component_name;
	std::string message;
};

/// Outcome of one reconcile (doc 06).
struct reconcile_report {
	std::vector<std::string> created;
	std::vector<std::string> updated;
	std::vector<std::string> removed;
	std::vector<component_error> errors;
};

namespace detail {

/// Outcome of one section of a reconcile (doc 06): created / updated / one per-component error.
struct section_result {
	std::optional<std::string> created;
	bool updated = false;
	std::optional<component_error> error;
};

/// One queued operation of the FIFO gate: the wake-up signal emitted by release(), and the
/// flag the waiting coroutine polls to know it was resumed (doc 06).
struct gate_waiter {
	std::shared_ptr<boost::asio::cancellation_signal> signal =
	    std::make_shared<boost::asio::cancellation_signal>();
	std::shared_ptr<std::atomic<bool>> woken = std::make_shared<std::atomic<bool>>(false);
	/// False once the coroutine that queued this waiter has been destroyed without being
	/// resumed: release() skips dead waiters, so the gate can never be transferred to a
	/// coroutine that no longer exists (which would leave busy_ stuck true forever).
	std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
};

/// FIFO operation queue on the control strand (doc 06). A strand serializes handler
/// invocations, not coroutine continuations across co_await, so complete manager operations
/// hold the gate from before their first suspension until they have fully finished —
/// including all their asynchronous stop waits — and the next operation starts only then.
class operation_gate : public std::enable_shared_from_this<operation_gate> {
  public:
	explicit operation_gate(boost::asio::any_io_executor strand) : strand_(std::move(strand)) {}
	~operation_gate() = default;

	operation_gate(const operation_gate &) = delete;
	operation_gate &operator=(const operation_gate &) = delete;
	operation_gate(operation_gate &&) = delete;
	operation_gate &operator=(operation_gate &&) = delete;

	/// Suspends the calling coroutine until every previously acquired operation has been
	/// released, then takes the gate. Control strand only.
	[[nodiscard]] boost::asio::awaitable<void> acquire();
	/// Hands the gate to the next queued LIVE operation, or frees it when none is queued.
	/// Control strand only.
	void release();

  private:
	/// Pops dead waiters, then wakes the front live one — both on the control strand, so the
	/// liveness check and the wakeup are atomic with respect to a waiter's frame destruction.
	void release_on_strand();

	boost::asio::any_io_executor strand_;
	bool busy_ = false;
	/// The queued operations, in FIFO order; release() wakes the front one (doc 06).
	std::deque<gate_waiter> waiters_;
};

} // namespace detail

/// The component manager (doc 06). Not thread-safe by itself: every method is control-strand
/// only (doc 05 invariant 1). Mutating methods are coroutines serialized through the FIFO
/// operation gate; read-only queries are synchronous.
class DATADOG_API component_manager {
  public:
	/// Hands out a fresh per-component strand (doc 05); wired to worker_pool::next_strand().
	using strand_factory = std::function<boost::asio::any_io_executor()>;

	component_manager(strand_factory next_strand, boost::asio::any_io_executor control_strand,
	                  std::vector<std::filesystem::path> plugin_search_path);
	/// Hard precondition: the manager must be empty — co_await stop_all() first (doc 05
	/// shutdown sequence). Destroying it with live components would destroy component objects
	/// and release plugin handles while run() coroutines are still active, so the destructor
	/// terminates the process on a non-empty manager (not just an assert, which NDEBUG would
	/// compile out).
	~component_manager();

	component_manager(const component_manager &) = delete;
	component_manager &operator=(const component_manager &) = delete;
	component_manager(component_manager &&) = delete;
	component_manager &operator=(component_manager &&) = delete;

	// --- Lifecycle operations: coroutines, awaited on the control strand, serialized through
	// the FIFO gate (doc 06) ---

	/// Parses the file (doc 03), then reconciles. Atomic with respect to parse errors: a file
	/// that fails to parse leaves the running components untouched.
	auto load_config_file(std::filesystem::path path)
	    -> boost::asio::awaitable<std::expected<reconcile_report, config_error>>;
	/// Diffs the tree against the live components by component name: new -> create (loading the
	/// plugin on demand), changed params -> field_view::set hot update, plugin change ->
	/// destroy + recreate, removed -> the three-branch removal protocol.
	auto reconcile(config_tree tree) -> boost::asio::awaitable<reconcile_report>;
	/// Instantiates one component now (the IPC `load` command). The component name is
	/// explicit_name, or "<plugin>#<n>" with n = the first occurrence number whose name is free
	/// (probed, so holes left by earlier unloads are reused and never collide).
	auto load_component(std::string plugin, config_params params,
	                    std::optional<std::string> explicit_name)
	    -> boost::asio::awaitable<std::expected<std::string, manager_error>>;
	/// Stops and destroys one component (the IPC `unload` command); releases the plugin when it
	/// was the last component of it (doc 02). The name is owned: the coroutine suspends at the
	/// gate before using it.
	auto unload_component(std::string component_name)
	    -> boost::asio::awaitable<std::expected<void, manager_error>>;
	/// Applies one parameter at runtime (the IPC `set` command): the value string is parsed with
	/// the doc-03 value grammar, then applied through field_view::set (atomic store, hot).
	/// Both arguments are owned: the coroutine suspends at the gate before using them.
	auto set_param(param_address target, std::string value)
	    -> boost::asio::awaitable<std::expected<void, manager_error>>;
	/// Stops every component in reverse creation order and releases every plugin (the shutdown
	/// sweep of doc 05).
	auto stop_all() -> boost::asio::awaitable<void>;

	// --- Read-only queries: plain functions, control strand only (no suspension) ---

	[[nodiscard]] std::vector<component_info> list() const;
	/// Synchronous (never suspends), so the address can be a const reference.
	[[nodiscard]] std::expected<config_value, manager_error>
	get_param(const param_address &target) const;
	/// Config of one component, or of all of them as {name: {...}} (the IPC `dump` command).
	[[nodiscard]] std::expected<boost::json::value, manager_error>
	dump(std::optional<std::string_view> component_name) const;
	/// The plugin's config schema, loading the plugin on demand (the IPC `schema` command).
	[[nodiscard]] std::expected<config_schema, manager_error> schema(std::string_view plugin);

	[[nodiscard]] std::size_t component_count() const noexcept { return components_.size(); }
	[[nodiscard]] std::size_t loaded_plugin_count() const noexcept {
		return registry_.loaded_count();
	}

  private:
	/// Transparent comparator so string_view lookups don't build a std::string.
	using component_map = std::map<std::string, component_entry, std::less<>>;

	auto reconcile_impl(config_tree tree) -> boost::asio::awaitable<reconcile_report>;
	/// Handles one section of a reconcile: plugin change (build first, then recreate), new
	/// component, or hot update. Control strand only.
	auto reconcile_section(config_section section)
	    -> boost::asio::awaitable<detail::section_result>;
	/// Drops the registry's handle for `plugin` when no live component uses it (on-demand
	/// plugin lifetime, doc 02). Control strand only.
	void release_plugin_if_unused(std::string_view plugin);
	/// Loads the plugin, validates the params and instantiates the component WITHOUT touching
	/// the live map — so a reconcile can build and validate the replacement before removing
	/// the old entry (the old config keeps running on failure, doc 06). On any failure the
	/// plugin is released again when no live component uses it.
	auto build_component(config_section section)
	    -> boost::asio::awaitable<std::expected<component_entry, manager_error>>;
	/// Inserts a built entry into the map and co_spawns its run() (doc 05).
	void register_component(component_entry entry);
	auto create_component(config_section section)
	    -> boost::asio::awaitable<std::expected<void, manager_error>>;
	/// The three-branch removal protocol of doc 06: claims removal ownership synchronously when
	/// possible, otherwise only registers a waiter on the entry's stop state.
	auto remove_entry(component_map::iterator entry_it) -> boost::asio::awaitable<void>;
	void destroy_entry(component_map::iterator entry_it);

	strand_factory next_strand_;
	boost::asio::any_io_executor control_strand_;
	plugin_registry registry_;
	component_map components_; ///< keyed by component name, control strand only
	/// Shared so release() can post a self-referencing transfer lambda without a raw pointer
	/// (AGENTS.md); the manager outlives all its operations (dtor contract, doc 06).
	std::shared_ptr<detail::operation_gate> gate_;
	std::uint64_t next_sequence_ = 0;
};

} // namespace datadog
