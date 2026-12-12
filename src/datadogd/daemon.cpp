// src/datadogd/daemon.cpp — datadogd run loop: the doc 05 startup and shutdown sequences over
// the core building blocks (worker_pool, control_plane, component_manager, ipc_server).

#include "daemon.hpp"

#include <datadog/component_manager.hpp>
#include <datadog/config_grammar.hpp>
#include <datadog/ipc.hpp>
#include <datadog/logging.hpp>
#include <datadog/plugin_registry.hpp>
#include <datadog/severity.hpp>

#include "executors.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
// co_spawn is declared through the BOOST_ASIO_INITFN_AUTO_RESULT_TYPE macros, so
// misc-include-cleaner cannot map the symbol to this public header.
#include <boost/asio/co_spawn.hpp> // NOLINT(misc-include-cleaner)
#include <boost/asio/use_awaitable.hpp>
#include <boost/log/sources/record_ostream.hpp>
#include <boost/log/sources/severity_feature.hpp>

#include <atomic>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <sstream>
#include <type_traits>
#include <utility>

// SIGUSR1/SIGTERM are macros from the public C signal header; <csignal> does not map them for
// misc-include-cleaner on glibc.
// NOLINTNEXTLINE(modernize-deprecated-headers,hicpp-deprecated-headers)
#include <signal.h>

namespace datadog::daemon {

namespace {

component_logger &core_log() {
	static component_logger logger = make_component_logger("core", core_log_level());
	return logger;
}

/// Everything the startup/shutdown coroutines need. Held through a shared_ptr by every
/// coroutine frame (doc 05 invariant 2); the pool/control/manager are stack objects of
/// run_daemon(), which blocks on exit_promise until the shutdown sequence has finished, so the
/// references stay valid for the whole daemon lifetime.
struct daemon_context {
	std::reference_wrapper<worker_pool> pool;
	std::reference_wrapper<control_plane> control;
	std::reference_wrapper<component_manager> manager;
	std::shared_ptr<ipc_server> server;
	std::filesystem::path config_path;
	/// Set synchronously (control strand) by the first shutdown trigger; guards against a
	/// second SIGTERM / shutdown command running the sequence twice.
	std::shared_ptr<std::atomic<bool>> shutdown_started =
	    std::make_shared<std::atomic<bool>>(false);
	std::shared_ptr<std::promise<int>> exit_promise = std::make_shared<std::promise<int>>();
};

/// Runs a coroutine on the control strand; the returned future completes with the coroutine's
/// exception, if any (doc 05: a throwing handler must not kill the control thread).
template <typename Coro>
std::future<std::exception_ptr> spawn_on_control(const std::shared_ptr<daemon_context> &ctx,
                                                 Coro coro) {
	const auto promise = std::make_shared<std::promise<std::exception_ptr>>();
	auto future = promise->get_future();
	// NOLINTNEXTLINE(misc-include-cleaner) — co_spawn is macro-declared, unmappable
	boost::asio::co_spawn(
	    ctx->control.get().strand(), std::move(coro),
	    [promise](const std::exception_ptr &error) mutable { promise->set_value(error); });
	return future;
}

/// SIGUSR1 / IPC reload: re-read the config file and reconcile (doc 05, doc 06).
auto reload_config(std::shared_ptr<daemon_context> ctx) -> boost::asio::awaitable<void> {
	const auto report = co_await ctx->manager.get().load_config_file(ctx->config_path);
	if (!report) {
		BOOST_LOG_SEV(core_log(), severity::error)
		    << "reload failed, keeping the running configuration: " << to_string(report.error());
		co_return;
	}
	BOOST_LOG_SEV(core_log(), severity::info)
	    << "reloaded " << ctx->config_path.string() << ": " << report->created.size()
	    << " created, " << report->updated.size() << " updated, " << report->removed.size()
	    << " removed, " << report->errors.size() << " errors";
	for (const auto &error : report->errors) {
		BOOST_LOG_SEV(core_log(), severity::warning)
		    << "component " << error.component_name << ": " << error.message;
	}
}

/// The doc 05 shutdown sequence, on the control strand:
/// draining -> stop acceptor -> drain in-flight manager operations (the FIFO gate of the
/// stop_all operation, doc 06) -> stop all components -> close IPC connections -> flush logging.
auto shutdown_sequence(std::shared_ptr<daemon_context> ctx) -> boost::asio::awaitable<void> {
	if (ctx->shutdown_started->exchange(true, std::memory_order_acq_rel)) {
		co_return; // a shutdown is already running: exactly-once (doc 05)
	}
	BOOST_LOG_SEV(core_log(), severity::info) << "shutdown: draining";
	ctx->server->set_draining();
	ctx->server->stop_accept();
	// stop_all() first acquires the FIFO operation gate, so every in-flight manager operation
	// has fully finished before the components are stopped (doc 05 shutdown steps 3-5).
	co_await ctx->manager.get().stop_all();
	ctx->server->close_connections();
	co_await ctx->server->wait_connections_closed();
	stop_logging(); // doc 04: flush + remove all sinks, before the io_contexts stop (doc 05)
	ctx->exit_promise->set_value(0);
}

/// Waits for signals on the control strand (doc 05): SIGUSR1 reloads, SIGTERM/SIGINT shut down.
auto signal_loop(std::shared_ptr<daemon_context> ctx) -> boost::asio::awaitable<void> {
	for (;;) {
		auto [error, signal_number] = co_await ctx->control.get().signals().async_wait(
		    boost::asio::as_tuple(boost::asio::use_awaitable));
		if (error) {
			co_return;
		}
		if (signal_number == SIGUSR1) {
			// No lifecycle mutation once shutdown has started (doc 05): a reload queued behind
			// the shutdown's FIFO gate could recreate components during teardown.
			if (ctx->shutdown_started->load(std::memory_order_acquire)) {
				BOOST_LOG_SEV(core_log(), severity::warning)
				    << "ignoring SIGUSR1: shutdown already in progress";
			} else {
				(void)spawn_on_control(ctx, reload_config(ctx));
			}
		} else {
			(void)spawn_on_control(ctx, shutdown_sequence(ctx));
		}
	}
}

/// Control-strand bootstrap (doc 05 startup steps 5-7): start the IPC server, reconcile the
/// initial config, arm the signal loop.
auto bootstrap(std::shared_ptr<daemon_context> ctx, config_tree tree)
    -> boost::asio::awaitable<void> {
	const auto started = ctx->server->start();
	if (!started) {
		BOOST_LOG_SEV(core_log(), severity::error)
		    << "cannot start the IPC server: " << started.error();
		ctx->exit_promise->set_value(1);
		co_return;
	}
	BOOST_LOG_SEV(core_log(), severity::info)
	    << "listening on " << ctx->server->socket_path().string();
	const auto report = co_await ctx->manager.get().reconcile(std::move(tree));
	BOOST_LOG_SEV(core_log(), severity::info)
	    << "initial reconcile: " << report.created.size() << " created, " << report.updated.size()
	    << " updated, " << report.removed.size() << " removed, " << report.errors.size()
	    << " errors";
	for (const auto &error : report.errors) {
		BOOST_LOG_SEV(core_log(), severity::warning)
		    << "component " << error.component_name << ": " << error.message;
	}
	(void)spawn_on_control(ctx, signal_loop(ctx));
}

/// The coroutine body of run_on_control_and_wait, as a plain function: a capturing lambda
/// coroutine would trip cppcoreguidelines-avoid-capturing-lambda-coroutines.
template <typename T>
boost::asio::awaitable<void>
run_and_set_coro(std::shared_ptr<std::promise<T>> promise,
                 std::function<boost::asio::awaitable<T>()> operation) {
	if constexpr (std::is_void_v<T>) {
		co_await operation();
		promise->set_value();
	} else {
		promise->set_value(co_await operation());
	}
}

/// Runs one awaitable-returning callable on the control strand and waits for it (used on the
/// main thread to drain the manager before stopping the executors).
template <typename T>
T run_on_control_and_wait(control_plane &control,
                          std::function<boost::asio::awaitable<T>()> operation) {
	const auto promise = std::make_shared<std::promise<T>>();
	auto future = promise->get_future();
	// NOLINTNEXTLINE(misc-include-cleaner) — co_spawn is macro-declared, unmappable
	boost::asio::co_spawn(control.strand(), run_and_set_coro<T>(promise, std::move(operation)),
	                      [promise](const std::exception_ptr &error) mutable {
		                      if (error != nullptr) {
			                      promise->set_exception(error);
		                      }
	                      });
	return future.get();
}

} // namespace

int run_daemon(const std::filesystem::path &config_file) {
	// Startup step 2 (doc 05), on the main thread before any executor exists: read + parse the
	// config file. Failures are reported on stderr because logging is not up yet.
	// config_file is operator-supplied via --config (root process, root-owned config file,
	// doc 07); the IPC `reload` command reuses that startup path and never accepts a
	// client-supplied path. No untrusted input reaches this sink.
	// no-dd-sa:datadog/cpp-pathtraversal
	const std::ifstream input(config_file);
	if (!input) {
		std::cerr << "datadogd: cannot open config file '" << config_file.string() << "'\n";
		return 1;
	}
	std::ostringstream content;
	content << input.rdbuf();
	auto tree = parse_config(content.str());
	if (!tree) {
		std::cerr << "datadogd: " << config_file.string() << ": " << to_string(tree.error())
		          << '\n';
		return 1;
	}
	// Startup step 3: logging from [core] (doc 04).
	const auto logging_config = logging_config_from_params(tree->core);
	if (!logging_config) {
		std::cerr << "datadogd: [core]: " << logging_config.error() << '\n';
		return 1;
	}
	const auto logging_started = start_logging(*logging_config);
	if (!logging_started) {
		std::cerr << "datadogd: " << logging_started.error() << '\n';
		return 1;
	}
	// Startup step 4: worker pool + control plane (doc 05).
	const auto thread_count = resolve_thread_count(tree->core);
	if (!thread_count) {
		BOOST_LOG_SEV(core_log(), severity::error) << thread_count.error();
		stop_logging();
		return 1;
	}
	const auto search_path = plugin_registry::resolve_search_path(tree->core);
	const auto socket_path = socket_path_from_params(tree->core);
	if (!socket_path) {
		BOOST_LOG_SEV(core_log(), severity::error) << socket_path.error();
		stop_logging();
		return 1;
	}
	worker_pool pool(*thread_count);
	control_plane control;
	component_manager manager([&pool] { return pool.next_strand(); }, control.strand(),
	                          search_path);
	const auto ctx = std::make_shared<daemon_context>(daemon_context{
	    .pool = std::ref(pool),
	    .control = std::ref(control),
	    .manager = std::ref(manager),
	    .server = nullptr,
	    .config_path = config_file,
	});
	// Startup step 5: the IPC server (doc 07). Its shutdown callback spawns the doc 05 shutdown
	// sequence on the control strand; the weak_ptr breaks the ctx <-> server reference cycle.
	ctx->server = std::make_shared<ipc_server>(
	    control.strand(), pool.next_strand(), std::ref(manager), *socket_path, config_file,
	    [weak_ctx = std::weak_ptr<daemon_context>(ctx)] {
		    if (const auto locked = weak_ctx.lock()) {
			    (void)spawn_on_control(locked, shutdown_sequence(locked));
		    }
	    });
	pool.start();
	control.start();
	// Startup steps 6-7: initial reconcile on the control strand, then block the main thread
	// until the shutdown sequence completes.
	const auto bootstrap_error = spawn_on_control(ctx, bootstrap(ctx, std::move(*tree))).get();
	if (bootstrap_error != nullptr) {
		try {
			std::rethrow_exception(bootstrap_error);
		} catch (const std::exception &error) {
			BOOST_LOG_SEV(core_log(), severity::error) << "startup failed: " << error.what();
		}
		ctx->exit_promise->set_value(1);
	}
	const int exit_code = ctx->exit_promise->get_future().get();
	// Drain the manager on the still-running control strand (a no-op after a clean stop_all;
	// guarantees the manager is empty on abnormal paths too — its destructor terminates
	// otherwise, doc 06), then stop and join everything (doc 05 shutdown step 7).
	run_on_control_and_wait<void>(control, [&manager] { return manager.stop_all(); });
	control.stop();
	pool.stop();
	stop_logging(); // no-op after a clean shutdown (already flushed there); covers startup errors
	return exit_code;
}

} // namespace datadog::daemon
