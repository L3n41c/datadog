// src/core/component_manager.cpp — implementation of component_manager.hpp (doc 06).

#include <datadog/component_manager.hpp>

#include "executors.hpp"

#include <datadog/config.hpp>
#include <datadog/config_grammar.hpp>
#include <datadog/logging.hpp>
#include <datadog/plugin_api.hpp>
#include <datadog/plugin_registry.hpp>
#include <datadog/severity.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/cancellation_type.hpp>
// co_spawn is declared through the BOOST_ASIO_INITFN_AUTO_RESULT_TYPE macros, so
// misc-include-cleaner cannot see it (same NOLINT as src/core/executors.cpp).
#include <boost/asio/co_spawn.hpp> // NOLINT(misc-include-cleaner)
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/json/object.hpp>
#include <boost/log/sources/record_ostream.hpp>
#include <boost/log/sources/severity_feature.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace datadog {

namespace {

/// The manager's own logger on the daemon-wide "core" channel (doc 04).
component_logger &manager_log() {
	static component_logger logger = make_component_logger("core", core_log_level());
	return logger;
}

/// Loads a plugin after authorizing its name (doc 02, CWE-829): the name comes from the config
/// file or from an IPC caller, so two checks run here, visibly, before any library is opened —
/// the path-traversal charset guard, then membership in the approved-plugin allowlist (the
/// lib<name>.so files physically installed in the trusted, root-owned search-path directories).
[[nodiscard]] auto load_plugin_checked(plugin_registry &registry, std::string_view name)
    -> std::expected<std::shared_ptr<const plugin_descriptor>, plugin_error> {
	if (!is_valid_plugin_name(name)) {
		return std::unexpected(plugin_error{
		    .code = plugin_error_code::invalid_name,
		    .message =
		        "invalid plugin name '" + std::string(name) + "': only [A-Za-z0-9_-] are allowed",
		});
	}
	// Already loaded? Reuse the handle directly: the allowlist scan below does directory I/O
	// and must not reject a resident plugin whose file was unlinked after loading.
	if (registry.is_loaded(name)) {
		return registry.load(name);
	}
	const auto installed = registry.installed_plugins();
	if (std::ranges::find(installed, name) == installed.end()) {
		return std::unexpected(plugin_error{
		    .code = plugin_error_code::not_found,
		    .message = "plugin '" + std::string(name) +
		               "' is not in the approved plugin allowlist (installed in the plugin path)",
		});
	}
	// The name is charset-validated and allowlisted above, and load() additionally confines the
	// candidate to the search path and trust-checks every path component (non-symlink,
	// root/euid-owned, not group/other-writable). The plugin directory is the trust boundary of
	// the design (doc 02); signature verification is out of scope for locally-installed,
	// root-owned plugins.
	// no-dd-sa:datadog/cpp-supplychain
	return registry.load(name);
}

/// Releases the operation gate when the enclosing coroutine frame is destroyed (doc 06).
class gate_guard {
  public:
	explicit gate_guard(detail::operation_gate &gate) noexcept : gate_(gate) {}
	gate_guard(const gate_guard &) = delete;
	gate_guard &operator=(const gate_guard &) = delete;
	gate_guard(gate_guard &&) = delete;
	gate_guard &operator=(gate_guard &&) = delete;
	~gate_guard() noexcept {
		try {
			gate_.get().release();
		} catch (...) {
			std::terminate(); // a gate release must never throw; nothing can be done here
		}
	}

  private:
	std::reference_wrapper<detail::operation_gate> gate_;
};

/// Suspends the calling coroutine until `woken` is set, by waiting on a never-expiring timer
/// bound to `signal`'s cancellation slot: the emission cancels the wait and the loop re-checks
/// `woken`. Control strand only (the slot is connected synchronously, before any suspension,
/// so an emission can never be missed). Coroutine parameters are taken by value: they are
/// copied into the coroutine frame, so they stay valid for the whole suspension.
auto wait_until(boost::asio::any_io_executor strand,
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

/// Registers a waiter on `stop` and suspends until the completion broadcast (doc 06); returns
/// immediately when the stop state is already stopped. Control strand only: the check and the
/// waiter registration happen synchronously, before any suspension (doc 05 invariant 1), and
/// the broadcast also runs on the control strand.
auto wait_for_completion(boost::asio::any_io_executor strand, std::shared_ptr<stop_state> stop)
    -> boost::asio::awaitable<void> {
	while (stop->state != component_state::stopped) {
		const auto signal = std::make_shared<boost::asio::cancellation_signal>();
		const auto woken = std::make_shared<std::atomic<bool>>(false);
		stop->waiters.emplace_back([signal, woken] {
			signal->emit(boost::asio::cancellation_type::all);
			woken->store(true, std::memory_order_release);
		});
		co_await wait_until(strand, signal, woken);
	}
}

[[nodiscard]] manager_error unknown_component_error(std::string_view component_name) {
	return {
	    .code = manager_error_code::unknown_component,
	    .message = "no component named '" + std::string(component_name) + "'",
	};
}

[[nodiscard]] auto find_field(const config_ref &ref, std::string_view key)
    -> std::vector<field_view>::const_iterator {
	return std::ranges::find_if(ref.fields,
	                            [&key](const field_view &field) { return field.name == key; });
}

/// Applies one section's params to an existing component (hot update, doc 03/06). ATOMIC per
/// component: the target value of every schema field — the section's param, or the schema
/// default when the key is absent (doc 03) — is first resolved and validated through
/// field_view::validate; only when ALL of them validate are they committed through
/// field_view::set. One bad key therefore leaves the running configuration untouched. Returns
/// {updated, error} (doc 06: the failed component is skipped).
[[nodiscard]] auto apply_params(component_entry &entry, const config_section &section)
    -> std::pair<bool, std::optional<component_error>> {
	const auto &ref = entry.object->config();
	const auto fail = [&section](std::string message) {
		return std::pair<bool, std::optional<component_error>>{
		    false,
		    component_error{
		        .component_name = section.component_name,
		        .message = std::move(message),
		    },
		};
	};
	for (const auto &[key, value] : section.params) {
		const auto in_schema = std::ranges::any_of(
		    entry.schema.fields, [&key](const field_schema &field) { return field.name == key; });
		if (!in_schema) {
			return fail("unknown key '" + key + "'");
		}
	}
	// Pass 1: resolve + validate every schema field before touching any live value.
	struct staged_field {
		std::size_t field_index; // into ref.fields, which outlives this function
		config_value value;
	};
	std::vector<staged_field> staged;
	staged.reserve(entry.schema.fields.size());
	for (const auto &schema_field : entry.schema.fields) {
		const auto param =
		    std::ranges::find_if(section.params, [&schema_field](const auto &key_value) {
			    return key_value.first == schema_field.name;
		    });
		const config_value &value =
		    param != section.params.end() ? param->second : schema_field.default_value;
		const auto field = find_field(ref, schema_field.name);
		if (field == ref.fields.end()) {
			return fail("schema field '" + schema_field.name + "' has no live field");
		}
		if (const auto valid = field->validate(value); !valid) {
			return fail("key '" + schema_field.name + "': " + valid.error());
		}
		staged.push_back(staged_field{
		    .field_index = static_cast<std::size_t>(std::distance(ref.fields.begin(), field)),
		    .value = value,
		});
	}
	// Pass 2: commit. set() re-runs the same conversion as validate(), so it cannot fail here.
	bool changed = false;
	for (const auto &staged_value : staged) {
		const auto &field = ref.fields.at(staged_value.field_index);
		if (field.get() != staged_value.value) {
			changed = true;
		}
		const auto applied = field.set(staged_value.value);
		if (!applied) {
			return fail("key '" + field.name + "': " + applied.error());
		}
	}
	return {changed, std::nullopt};
}

/// Reads the whole config file. Runs on a WORKER strand (co_spawn'd by load_config_file): a
/// blocking read must never run on the sole control-strand thread (doc 05). Read failures —
/// including file-buffer exceptions such as reading a directory — are translated into the
/// returned expected, never thrown.
auto read_config_file(std::filesystem::path config_path)
    -> boost::asio::awaitable<std::expected<std::string, config_error>> {
	try {
		// config_path is operator-supplied via the daemon's --config CLI (root process,
		// root-owned config file, doc 07); the IPC `reload` command reuses that startup path and
		// never accepts a client-supplied path. No untrusted input reaches this sink.
		// no-dd-sa:datadog/cpp-pathtraversal
		std::ifstream stream(config_path, std::ios::binary);
		if (!stream) {
			co_return std::unexpected(config_error{
			    .line = 1,
			    .column = 1,
			    .message = "cannot open '" + config_path.string() + "'",
			});
		}
		const std::string text{std::istreambuf_iterator<char>(stream),
		                       std::istreambuf_iterator<char>()};
		if (stream.bad()) {
			co_return std::unexpected(config_error{
			    .line = 1,
			    .column = 1,
			    .message = "cannot read '" + config_path.string() + "'",
			});
		}
		co_return text;
	} catch (const std::exception &error) {
		co_return std::unexpected(config_error{
		    .line = 1,
		    .column = 1,
		    .message = "cannot read '" + config_path.string() + "': " + error.what(),
		});
	} catch (...) {
		co_return std::unexpected(config_error{
		    .line = 1,
		    .column = 1,
		    .message = "cannot read '" + config_path.string() + "'",
		});
	}
}

/// Waits until the component strand has drained the coroutine frame unwinding that Asio posts
/// there when the co_spawn completion handler is destroyed (~awaitable_thread posts the frame
/// destruction to the component executor): the frame's code is instantiated in the plugin .so,
/// so it must be fully destroyed before the plugin is released — dlclose must never happen
/// before that (doc 02). The completion notification reaches the control strand before the
/// unwind is even posted, so ONE round-trip has no happens-before edge against it; TWO
/// sequential round-trips do: the second post is only enqueued after the first one executed on
/// the component strand, and the unwind post was enqueued by the component thread no later than
/// that — so the second round-trip always runs after the unwind (doc 05 invariant 5).
auto wait_for_frame_unwind(boost::asio::any_io_executor component_strand)
    -> boost::asio::awaitable<void> {
	co_await boost::asio::post(component_strand, boost::asio::as_tuple(boost::asio::use_awaitable));
	co_await boost::asio::post(component_strand, boost::asio::as_tuple(boost::asio::use_awaitable));
}

} // namespace

std::string_view to_string(component_state state) noexcept {
	switch (state) {
	case component_state::running:
		return "running";
	case component_state::stopping:
		return "stopping";
	case component_state::stopped:
		return "stopped";
	}
	return "unknown";
}

std::string_view to_string(manager_error_code code) noexcept {
	switch (code) {
	case manager_error_code::unknown_component:
		return "unknown_component";
	case manager_error_code::unknown_plugin:
		return "unknown_plugin";
	case manager_error_code::duplicate_component:
		return "duplicate_component";
	case manager_error_code::invalid_config:
		return "invalid_config";
	case manager_error_code::invalid_value:
		return "invalid_value";
	case manager_error_code::unknown_key:
		return "unknown_key";
	}
	return "unknown";
}

std::string to_string(const manager_error &error) {
	return std::string(to_string(error.code)) + ": " + error.message;
}

namespace detail {

auto operation_gate::acquire() -> boost::asio::awaitable<void> {
	if (!busy_) {
		busy_ = true;
		co_return;
	}
	const auto waiter = std::make_shared<gate_waiter>();
	waiters_.push_back(
	    *waiter); // copy: the signal/woken/alive shared_ptrs are shared with `waiter`
	// If this coroutine frame is destroyed while still queued (e.g. the awaiting operation is
	// cancelled), mark the waiter dead and unlink it, so release_on_strand() never transfers
	// the gate to a coroutine that no longer exists. The guard lives in the coroutine frame,
	// so it runs on the control strand — same strand as release_on_strand(), no locking needed.
	class waiter_guard {
	  public:
		waiter_guard(operation_gate &gate, std::shared_ptr<gate_waiter> waiter)
		    : gate_(gate), waiter_(std::move(waiter)) {}
		waiter_guard(const waiter_guard &) = delete;
		waiter_guard &operator=(const waiter_guard &) = delete;
		waiter_guard(waiter_guard &&) = delete;
		waiter_guard &operator=(waiter_guard &&) = delete;
		~waiter_guard() {
			if (waiter_->woken->load(std::memory_order_acquire)) {
				return; // resumed normally: the gate was transferred and released by the operation
			}
			waiter_->alive->store(false, std::memory_order_release);
			std::erase_if(gate_.get().waiters_, [&](const gate_waiter &entry) {
				return entry.signal == waiter_->signal;
			});
		}

	  private:
		std::reference_wrapper<operation_gate> gate_;
		std::shared_ptr<gate_waiter> waiter_;
	};
	const waiter_guard guard{*this, waiter};
	co_await wait_until(strand_, waiter->signal, waiter->woken);
	// Resumed by release_on_strand(): the gate ownership was transferred to this operation
	// (busy_ stays true on purpose). The guard's destructor sees woken == true and does nothing.
}

void operation_gate::release() {
	// The transfer decision is made ON the strand (posted, so a long chain of queued operations
	// does not grow the stack): the liveness check and the wakeup are then atomic with respect
	// to a waiter's frame destruction, which also happens on the control strand.
	const std::weak_ptr<operation_gate> self = shared_from_this();
	boost::asio::post(strand_, [self] {
		if (const auto gate = self.lock()) {
			gate->release_on_strand();
		}
	});
}

void operation_gate::release_on_strand() {
	while (!waiters_.empty()) {
		const auto waiter = std::move(waiters_.front());
		waiters_.pop_front();
		if (!waiter.alive->load(std::memory_order_acquire)) {
			continue; // dead waiter (its coroutine was destroyed while queued): skip it
		}
		waiter.signal->emit(boost::asio::cancellation_type::all);
		waiter.woken->store(true, std::memory_order_release);
		return; // busy_ stays true — ownership is transferred to this operation
	}
	busy_ = false;
}

} // namespace detail

component_manager::component_manager(strand_factory next_strand,
                                     boost::asio::any_io_executor control_strand,
                                     std::vector<std::filesystem::path> plugin_search_path)
    : next_strand_(std::move(next_strand)), control_strand_(std::move(control_strand)),
      registry_(std::move(plugin_search_path)),
      gate_(std::make_shared<detail::operation_gate>(control_strand_)) {}

component_manager::~component_manager() {
	// Hard precondition: stop_all() must have run first (doc 05 shutdown sequence).
	// Destroying live components here would destroy component objects and release plugin
	// handles while run() coroutine frames — whose code lives in the plugin .so — may still be
	// alive (doc 05 invariant 5), so a non-empty manager at destruction is a programming error
	// and terminates the process (assert alone would be compiled out under NDEBUG).
	if (!components_.empty()) {
		std::terminate();
	}
}

void component_manager::release_plugin_if_unused(std::string_view plugin) {
	const auto used = std::ranges::any_of(components_, [&plugin](const auto &name_and_entry) {
		return name_and_entry.second.plugin_name == plugin;
	});
	if (!used) {
		registry_.release(plugin);
	}
}

auto component_manager::load_config_file(std::filesystem::path config_path)
    -> boost::asio::awaitable<std::expected<reconcile_report, config_error>> {
	// Take the FIFO position BEFORE starting the read: a reload must not be overtaken by a
	// later reconcile/unload while its file read is in flight (doc 06). The gate is held
	// through the read, the parse and the reconcile; the read suspends on a worker strand, so
	// the control strand stays responsive for read-only queries meanwhile.
	co_await gate_->acquire();
	const gate_guard guard{*gate_};
	// The read runs on a worker strand, never on the sole control-strand thread (doc 05: no
	// blocking calls on the control executor); the coroutine resumes here afterwards. Regular
	// files cannot be registered with epoll and Asio's file API is compiled out with io_uring,
	// so the worker does a plain ifstream read.
	// Plain use_awaitable (no as_tuple): read_config_file never throws (it catches everything
	// and reports through its expected), so the awaitable delivers the expected directly.
	// NOLINTNEXTLINE(misc-include-cleaner) — co_spawn is macro-declared, unmappable to its header
	auto read = co_await boost::asio::co_spawn(
	    next_strand_(), read_config_file(std::move(config_path)), boost::asio::use_awaitable);
	if (!read) {
		co_return std::unexpected(read.error());
	}
	// Atomic with respect to parse errors (doc 06): nothing is applied before a successful
	// parse — the running components keep their current configuration.
	auto tree = parse_config(*read);
	if (!tree) {
		co_return std::unexpected(tree.error());
	}
	if (!tree->core.empty()) {
		BOOST_LOG_SEV(manager_log(), severity::info)
		    << "load_config_file: the [core] section is read once at daemon startup "
		       "(logging, thread count, plugin search path, socket — doc 03/05); a reload only "
		       "reconciles component sections, so [core] is ignored here (doc 06)";
	}
	co_return co_await reconcile_impl(std::move(*tree));
}

auto component_manager::reconcile(config_tree tree) -> boost::asio::awaitable<reconcile_report> {
	co_await gate_->acquire();
	const gate_guard guard{*gate_};
	co_return co_await reconcile_impl(std::move(tree));
}

/// Handles one section of a reconcile: plugin change (build first, then recreate), new
/// component, or hot update. Control strand only.
auto component_manager::reconcile_section(config_section section)
    -> boost::asio::awaitable<detail::section_result> {
	detail::section_result result;
	const auto name = section.component_name;
	const auto entry_it = components_.find(name);
	if (entry_it != components_.end() && entry_it->second.plugin_name != section.plugin) {
		// Same component name, different plugin: build and validate the replacement
		// FIRST, and only then remove the old entry (doc 06) — when the replacement fails,
		// the old component keeps running.
		auto built = co_await build_component(std::move(section));
		if (!built) {
			result.error = component_error{
			    .component_name = name,
			    .message = built.error().message,
			};
			BOOST_LOG_SEV(manager_log(), severity::warning)
			    << "reconcile: cannot recreate component '" << name
			    << "': " << built.error().message;
		} else {
			co_await remove_entry(entry_it);
			register_component(std::move(*built));
			result.created = name;
		}
		co_return result;
	}
	if (entry_it == components_.end()) {
		// New component: load the plugin on demand, validate, instantiate, co_spawn run(). On
		// failure only that component is skipped, the rest of the config still applies.
		auto created_op = create_component(std::move(section));
		auto created = co_await std::move(created_op);
		if (created) {
			result.created = name;
		} else {
			result.error = component_error{
			    .component_name = name,
			    .message = created.error().message,
			};
			BOOST_LOG_SEV(manager_log(), severity::warning)
			    << "reconcile: cannot create component '" << name
			    << "': " << created.error().message;
		}
	} else {
		auto [updated, error] = apply_params(entry_it->second, section);
		result.updated = updated;
		result.error = std::move(error);
	}
	co_return result;
}

auto component_manager::reconcile_impl(config_tree tree)
    -> boost::asio::awaitable<reconcile_report> {
	reconcile_report report;
	std::set<std::string> desired;
	for (const auto &section : tree.sections) {
		desired.insert(section.component_name);
	}
	for (auto &section : tree.sections) {
		const auto name = section.component_name;
		auto result = co_await reconcile_section(std::move(section));
		if (result.created) {
			report.created.push_back(std::move(*result.created));
		}
		if (result.updated) {
			report.updated.push_back(name);
		}
		if (result.error) {
			report.errors.push_back(std::move(*result.error));
		}
	}
	// Removed components: present now, absent from the new tree.
	std::vector<std::string> to_remove;
	for (const auto &[name, entry] : components_) {
		if (!desired.contains(name)) {
			to_remove.push_back(name);
		}
	}
	for (const auto &name : to_remove) {
		co_await remove_entry(components_.find(name));
		report.removed.push_back(name);
	}
	co_return report;
}

auto component_manager::build_component(config_section section)
    -> boost::asio::awaitable<std::expected<component_entry, manager_error>> {
	auto handle = load_plugin_checked(registry_, section.plugin);
	if (!handle) {
		co_return std::unexpected(manager_error{
		    .code = manager_error_code::unknown_plugin,
		    .message = to_string(handle.error()),
		});
	}
	// On every failure path below, drop the registry's handle again when no live component
	// uses the plugin: a failed creation must not leave the library resident indefinitely
	// (on-demand plugin lifetime, doc 02).
	const auto release_if_unused = [this, plugin = section.plugin] {
		release_plugin_if_unused(plugin);
	};
	config_schema schema;
	std::optional<manager_error> failure;
	try {
		schema = (*handle)->describe_config();
	} catch (const std::exception &error) {
		// Only record the error here: the caught exception's type may be implemented in the
		// plugin, and it is destroyed when this catch block exits — the handle must still be
		// held then (doc 05 invariant 5), so the release happens after the block.
		failure = manager_error{
		    .code = manager_error_code::invalid_config,
		    .message = std::string("describe_config failed: ") + error.what(),
		};
	} catch (...) {
		failure = manager_error{
		    .code = manager_error_code::invalid_config,
		    .message = "describe_config threw a non-std exception",
		};
	}
	if (failure) {
		handle->reset();
		release_if_unused();
		co_return std::unexpected(*failure);
	}
	const auto strand = next_strand_();
	const create_params params{
	    .component_name = section.component_name,
	    .params = section.params,
	    .executor = strand,
	};
	std::unique_ptr<component> object;
	failure.reset();
	try {
		// The plugin validates the params against its own schema (doc 03) and throws.
		object = (*handle)->create(params);
	} catch (const std::exception &error) {
		// Same rule as above: record only, release after the catch block has exited.
		failure = manager_error{
		    .code = manager_error_code::invalid_config,
		    .message = error.what(),
		};
	} catch (...) {
		failure = manager_error{
		    .code = manager_error_code::invalid_config,
		    .message = "plugin factory threw a non-std exception",
		};
	}
	if (failure) {
		handle->reset();
		release_if_unused();
		co_return std::unexpected(*failure);
	}
	if (object == nullptr || object->component_name() != section.component_name ||
	    object->plugin_name() != section.plugin) {
		// Destroy the rejected component BEFORE dropping the handle: its destructor is plugin
		// code and must run while the .so is still mapped (doc 05 invariant 5).
		object.reset();
		handle->reset();
		release_if_unused();
		co_return std::unexpected(manager_error{
		    .code = manager_error_code::invalid_config,
		    .message =
		        "plugin '" + section.plugin + "' returned a component with a mismatched name",
		});
	}
	component_entry entry{
	    .component_name = section.component_name,
	    .plugin_name = section.plugin,
	    .descriptor = std::move(*handle),
	    .schema = std::move(schema),
	    .object = std::move(object),
	    .strand = strand,
	    .sequence = next_sequence_++,
	};
	// The stop state shares the plugin handle, so the .so stays mapped while the stop state —
	// and its exception_ptr, which may own a plugin-defined exception type — is alive (doc 05
	// invariant 5).
	entry.stop->plugin = entry.descriptor;
	co_return entry;
}

void component_manager::register_component(component_entry entry) {
	const auto stop = entry.stop;
	const auto name = entry.component_name;
	const auto entry_it = components_.emplace(name, std::move(entry)).first;
	// The completion handler runs on the control strand (launch_component posts it there, doc
	// 05): it only touches the entry's stop state, never the removal ownership (doc 06).
	launch_component(
	    {
	        .component_strand = entry_it->second.strand,
	        .control_strand = control_strand_,
	        .stop_signal = entry_it->second.stop_signal,
	        .on_complete =
	            [stop](const std::exception_ptr &error) {
		            if (error != nullptr) {
			            std::string what = "unknown non-std exception";
			            try {
				            std::rethrow_exception(error);
			            } catch (const std::exception &caught) {
				            what = caught.what();
			            } catch (...) {
				            what = "unknown non-std exception";
			            }
			            BOOST_LOG_SEV(manager_log(), severity::error)
			                << "component coroutine failed: " << what;
		            }
		            stop->result = error;
		            stop->state = component_state::stopped;
		            for (const auto &waiter : std::exchange(stop->waiters, {})) {
			            waiter();
		            }
	            },
	    },
	    *entry_it->second.object);
}

auto component_manager::create_component(config_section section)
    -> boost::asio::awaitable<std::expected<void, manager_error>> {
	if (components_.contains(section.component_name)) {
		const auto message = "component '" + section.component_name + "' already exists";
		co_return std::unexpected(manager_error{
		    .code = manager_error_code::duplicate_component,
		    .message = message,
		});
	}
	auto built = co_await build_component(std::move(section));
	if (!built) {
		co_return std::unexpected(built.error());
	}
	register_component(std::move(*built));
	co_return std::expected<void, manager_error>{};
}

auto component_manager::remove_entry(component_map::iterator entry_it)
    -> boost::asio::awaitable<void> {
	const auto stop = entry_it->second.stop;
	if (stop->state == component_state::running && !stop->has_removal_owner) {
		// Become the removal owner synchronously, before any suspension (doc 05 invariant 1):
		// post the cancellation emission onto the component's own strand, then wait for the
		// broadcast completion.
		stop->state = component_state::stopping;
		stop->has_removal_owner = true;
		post_component_stop(entry_it->second.strand, entry_it->second.stop_signal);
		co_await wait_for_completion(control_strand_, stop);
		co_await wait_for_frame_unwind(entry_it->second.strand);
		destroy_entry(entry_it);
		co_return;
	}
	if (stop->state == component_state::stopping ||
	    (stop->state == component_state::stopped && stop->has_removal_owner)) {
		// A removal is already in progress: only register a waiter, never destroy twice.
		co_await wait_for_completion(control_strand_, stop);
		co_return;
	}
	// Stopped without an owner: the coroutine finished spontaneously and the completion was
	// already broadcast — claim the removal now, no wait needed.
	stop->has_removal_owner = true;
	co_await wait_for_frame_unwind(entry_it->second.strand);
	destroy_entry(entry_it);
}

void component_manager::destroy_entry(component_map::iterator entry_it) {
	const auto plugin = std::move(entry_it->second.plugin_name);
	// The component is destroyed BEFORE the plugin handle is released: destruction must
	// complete before dlclose (doc 02). The stop state keeps its own copy of the descriptor
	// handle, so the .so also stays mapped until the last waiter — and the exception_ptr it
	// may hold — is gone (doc 05 invariant 5).
	entry_it->second.object.reset();
	components_.erase(entry_it);
	// The registry handle is dropped only when this was the last live component of the plugin;
	// the dlclose happens at refcount zero (doc 02).
	release_plugin_if_unused(plugin);
}

auto component_manager::load_component(std::string plugin, config_params params,
                                       std::optional<std::string> explicit_name)
    -> boost::asio::awaitable<std::expected<std::string, manager_error>> {
	co_await gate_->acquire();
	const gate_guard guard{*gate_};
	std::string name;
	if (explicit_name) {
		name = std::move(*explicit_name);
	} else {
		// Probe successive occurrence numbers until the generated name is unused: counting the
		// live components of the plugin would collide after a hole (plugin#0 unloaded while
		// plugin#1 remains).
		std::size_t occurrence = 0;
		while (components_.contains(plugin + "#" + std::to_string(occurrence))) {
			++occurrence;
		}
		name = plugin + "#" + std::to_string(occurrence);
	}
	if (components_.contains(name)) {
		co_return std::unexpected(manager_error{
		    .code = manager_error_code::duplicate_component,
		    .message = "component '" + name + "' already exists",
		});
	}
	config_section section{
	    .plugin = std::move(plugin),
	    .component_name = name,
	    .params = std::move(params),
	};
	auto created_op = create_component(std::move(section));
	auto created = co_await std::move(created_op);
	if (!created) {
		co_return std::unexpected(created.error());
	}
	co_return name;
}

auto component_manager::unload_component(std::string component_name)
    -> boost::asio::awaitable<std::expected<void, manager_error>> {
	// Owned by-value parameter (the frame may suspend at the gate): moved into a local so it
	// stays valid across the suspension.
	const auto name = std::move(component_name);
	co_await gate_->acquire();
	const gate_guard guard{*gate_};
	const auto entry_it = components_.find(name);
	if (entry_it == components_.end()) {
		co_return std::unexpected(unknown_component_error(name));
	}
	// In-process manager API; the only remote surface is the IPC server (doc 07) which
	// authorizes via the Unix socket permissions (0660) and audits every command with
	// SO_PEERCRED (uid/pid).
	// no-dd-sa:datadog/cpp-accesscontrol
	co_await remove_entry(entry_it);
	co_return std::expected<void, manager_error>{};
}

auto component_manager::set_param(param_address target, std::string value)
    -> boost::asio::awaitable<std::expected<void, manager_error>> {
	// Owned by-value parameters (the frame may suspend at the gate): moved into locals so they
	// stay valid across the suspension.
	const auto owned_target = std::move(target);
	const auto owned_value = std::move(value);
	co_await gate_->acquire();
	const gate_guard guard{*gate_};
	const auto entry_it = components_.find(owned_target.component);
	if (entry_it == components_.end()) {
		co_return std::unexpected(unknown_component_error(owned_target.component));
	}
	// The value grammar of doc 03, reused by the IPC `set` command (doc 07).
	auto parsed = parse_value(owned_value);
	if (!parsed) {
		co_return std::unexpected(manager_error{
		    .code = manager_error_code::invalid_value,
		    .message = to_string(parsed.error()),
		});
	}
	const auto &ref = entry_it->second.object->config();
	const auto field = find_field(ref, owned_target.key);
	if (field == ref.fields.end()) {
		co_return std::unexpected(manager_error{
		    .code = manager_error_code::unknown_key,
		    .message = "no config key '" + owned_target.key + "'",
		});
	}
	// See unload_component: authorization happens at the IPC socket boundary (perms 0660 +
	// SO_PEERCRED audit, doc 07), not in this in-process API.
	// no-dd-sa:datadog/cpp-accesscontrol
	auto applied = field->set(*parsed);
	if (!applied) {
		const auto message = "key '" + owned_target.key + "': " + applied.error();
		co_return std::unexpected(manager_error{
		    .code = manager_error_code::invalid_value,
		    .message = message,
		});
	}
	co_return std::expected<void, manager_error>{};
}

auto component_manager::stop_all() -> boost::asio::awaitable<void> {
	co_await gate_->acquire();
	const gate_guard guard{*gate_};
	// Reverse creation order (doc 05 shutdown sequence). The sweep keeps a snapshot of
	// (name, sequence) pairs — remove_entry erases entries, so no pointer/reference into the
	// map may be retained across the co_await (AGENTS.md: no raw pointers).
	std::vector<std::pair<std::string, std::uint64_t>> snapshot;
	snapshot.reserve(components_.size());
	for (const auto &[name, entry] : components_) {
		snapshot.emplace_back(name, entry.sequence);
	}
	std::ranges::sort(snapshot, [](const auto &first, const auto &second) {
		return first.second > second.second;
	});
	for (const auto &item : snapshot) {
		co_await remove_entry(components_.find(item.first));
	}
}

std::vector<component_info> component_manager::list() const {
	std::vector<component_info> result;
	result.reserve(components_.size());
	for (const auto &[name, entry] : components_) {
		result.push_back(component_info{
		    .component_name = entry.component_name,
		    .plugin_name = entry.plugin_name,
		    .state = entry.stop->state,
		});
	}
	return result;
}

std::expected<config_value, manager_error>
component_manager::get_param(const param_address &target) const {
	const auto entry_it = components_.find(target.component);
	if (entry_it == components_.end()) {
		return std::unexpected(unknown_component_error(target.component));
	}
	const auto &ref = entry_it->second.object->config();
	const auto field = find_field(ref, target.key);
	if (field == ref.fields.end()) {
		return std::unexpected(manager_error{
		    .code = manager_error_code::unknown_key,
		    .message = "no config key '" + std::string(target.key) + "'",
		});
	}
	// See unload_component: authorization happens at the IPC socket boundary (perms 0660 +
	// SO_PEERCRED audit, doc 07), not in this in-process API.
	// no-dd-sa:datadog/cpp-accesscontrol
	return field->get();
}

std::expected<boost::json::value, manager_error>
component_manager::dump(std::optional<std::string_view> component_name) const {
	if (component_name) {
		const auto entry_it = components_.find(*component_name);
		if (entry_it == components_.end()) {
			return std::unexpected(unknown_component_error(*component_name));
		}
		// See unload_component: authorization happens at the IPC socket boundary (perms 0660 +
		// SO_PEERCRED audit, doc 07).
		// no-dd-sa:datadog/cpp-accesscontrol
		return to_json(entry_it->second.object->config());
	}
	boost::json::object result;
	for (const auto &[name, entry] : components_) {
		// Same: the IPC socket boundary authorizes the caller (doc 07).
		// no-dd-sa:datadog/cpp-accesscontrol
		result.insert_or_assign(entry.component_name, to_json(entry.object->config()));
	}
	return result;
}

std::expected<config_schema, manager_error> component_manager::schema(std::string_view plugin) {
	auto handle = load_plugin_checked(registry_, plugin);
	if (!handle) {
		return std::unexpected(manager_error{
		    .code = manager_error_code::unknown_plugin,
		    .message = to_string(handle.error()),
		});
	}
	// describe_config is plugin code and may throw; schema() promises an expected, so the
	// exception is normalized into an error here. The catch blocks only RECORD the error: the
	// caught exception's type may be implemented in the plugin and it is destroyed when the
	// catch block exits, so the handle is dropped only after that (doc 05 invariant 5).
	config_schema result;
	std::optional<manager_error> failure;
	try {
		result = (*handle)->describe_config();
	} catch (const std::exception &error) {
		failure = manager_error{
		    .code = manager_error_code::invalid_config,
		    .message = std::string("describe_config failed: ") + error.what(),
		};
	} catch (...) {
		failure = manager_error{
		    .code = manager_error_code::invalid_config,
		    .message = "describe_config threw a non-std exception",
		};
	}
	// Drop the registry handle only when no live component uses the plugin (doc 02); the
	// returned schema is self-contained (owned names, doc 03), so it stays valid after a
	// dlclose.
	handle->reset();
	release_plugin_if_unused(plugin);
	if (failure) {
		return std::unexpected(*failure);
	}
	return result;
}

} // namespace datadog
