// src/core/executors.hpp
// Execution model of the daemon (doc 05): a worker pool of io_contexts (one thread each) handing
// out per-component strands round-robin, a single-threaded control plane with its strand and
// signal_set, and the component launch/stop helpers used by the component manager (doc 06).
// Internal to libdatadog_core.so — plugins only ever see the type-erased any_io_executor handed
// to them in create_params::executor (doc 02). The header is not installed; DATADOG_API only
// makes the symbols reachable for the unit tests, which link libdatadog_core.so.

#pragma once

#include <datadog/api.hpp>
#include <datadog/config.hpp>
#include <datadog/plugin_api.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/strand.hpp>

#include <atomic>
#include <cstddef>
#include <exception>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace datadog {

/// Upper bound of the automatic worker count: `[core] threads: 0` resolves to
/// min(hardware_concurrency, kMaxAutoThreads), at least 1 (doc 05).
inline constexpr std::size_t kMaxAutoThreads = 16;

/// Resolves the `[core] threads` parameter (doc 03) to the worker pool size (doc 05).
[[nodiscard]] DATADOG_API std::expected<std::size_t, std::string>
resolve_thread_count(const config_params &core);

/// Worker pool (doc 05): N io_contexts, one thread each, each kept alive by a work_guard so
/// run() never exits while the pool is running. Components are pinned round-robin to a fresh
/// strand of one of the io_contexts — a strand serializes all handlers of one component.
class DATADOG_API worker_pool {
  public:
	explicit worker_pool(std::size_t thread_count);
	~worker_pool();

	worker_pool(const worker_pool &) = delete;
	worker_pool &operator=(const worker_pool &) = delete;
	worker_pool(worker_pool &&) = delete;
	worker_pool &operator=(worker_pool &&) = delete;

	/// Starts one thread per io_context. Idempotent.
	void start();
	/// Resets the work guards, stops the io_contexts and joins the threads. Idempotent; also
	/// called by the destructor. If called from a worker thread itself, the self-join is
	/// skipped and the join happens on a later stop() from another thread — the daemon always
	/// stops the pool from the control/main thread, never from a worker.
	void stop();

	[[nodiscard]] std::size_t thread_count() const noexcept { return contexts_.size(); }
	/// Next strand, assigned round-robin over the io_contexts (doc 05).
	[[nodiscard]] boost::asio::any_io_executor next_strand();

  private:
	std::vector<std::shared_ptr<boost::asio::io_context>> contexts_;
	std::vector<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> guards_;
	std::vector<std::thread> threads_;
	std::atomic<std::size_t> next_{0};
	std::atomic<bool> running_{false};
};

/// Control plane (doc 05): one io_context on one thread, every handler serialized by its strand.
/// Hosts the signal_set (SIGUSR1 reload, SIGTERM/SIGINT shutdown), the IPC server and the
/// component manager (docs 06, 07).
class DATADOG_API control_plane {
  public:
	control_plane();
	~control_plane();

	control_plane(const control_plane &) = delete;
	control_plane &operator=(const control_plane &) = delete;
	control_plane(control_plane &&) = delete;
	control_plane &operator=(control_plane &&) = delete;

	/// Starts the control thread. Idempotent.
	void start();
	/// Resets the work guard, stops the io_context and joins the thread. Idempotent; also called
	/// by the destructor. If called from a handler on the control thread itself (e.g. the IPC
	/// shutdown command), the self-join is skipped and the join happens on a later stop() from
	/// another thread, so the members are never destroyed while the runner is still unwinding.
	void stop();

	[[nodiscard]] boost::asio::any_io_executor strand() const { return strand_; }
	[[nodiscard]] boost::asio::io_context &io() noexcept { return *io_; }
	[[nodiscard]] boost::asio::signal_set &signals() noexcept { return signals_; }

  private:
	// The io_context is held through a shared_ptr so the runner thread can capture it by value —
	// no raw pointer crosses the thread boundary (doc 05 invariant 2).
	std::shared_ptr<boost::asio::io_context> io_;
	boost::asio::strand<boost::asio::io_context::executor_type> strand_;
	boost::asio::signal_set signals_; ///< created on the strand, so async_wait runs serialized
	boost::asio::executor_work_guard<boost::asio::io_context::executor_type> guard_;
	std::thread thread_;
};

/// Everything needed to launch one component (doc 05), except the component itself which is a
/// separate parameter. A struct rather than loose parameters so the two same-typed executors
/// cannot be swapped silently.
struct component_launch {
	boost::asio::any_io_executor component_strand; ///< the component's own strand (doc 05)
	boost::asio::any_io_executor control_strand;   ///< where the completion is reported
	std::shared_ptr<boost::asio::cancellation_signal> stop_signal; ///< bound to run()'s slot
	std::function<void(std::exception_ptr)> on_complete; ///< invoked on control_strand, once
};

/// Launches comp.run() on the component strand (doc 05): the coroutine's cancellation slot is
/// bound to the stop signal, and when the coroutine finishes on_complete is posted to the
/// control strand and invoked there exactly once, with the coroutine's exception (nullptr on a
/// clean return, including a caught cancellation).
DATADOG_API void launch_component(component_launch launch, component &comp);

/// Stops a component (doc 05): the emission of the stop signal is posted onto the component's
/// own strand — never invoked directly from another strand. The signal is captured by value so
/// it stays alive until the emission has actually run, even if the manager entry is erased
/// first (doc 06).
DATADOG_API void
post_component_stop(const boost::asio::any_io_executor &component_strand,
                    const std::shared_ptr<boost::asio::cancellation_signal> &stop_signal);

} // namespace datadog
