// src/core/executors.cpp — implementation of executors.hpp (doc 05).

#include "executors.hpp"

#include <datadog/config.hpp>
#include <datadog/logging.hpp>
#include <datadog/plugin_api.hpp>
#include <datadog/severity.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/cancellation_type.hpp>
// co_spawn is declared through the BOOST_ASIO_INITFN_AUTO_RESULT_TYPE macros, so
// misc-include-cleaner cannot map the symbol to this public header.
#include <boost/asio/co_spawn.hpp> // NOLINT(misc-include-cleaner)
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <boost/log/sources/record_ostream.hpp>
#include <boost/log/sources/severity_feature.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

// SIGUSR1/SIGTERM/SIGINT are macros from the public C signal header; <csignal> does not map
// them for misc-include-cleaner on glibc.
// NOLINTNEXTLINE(modernize-deprecated-headers,hicpp-deprecated-headers)
#include <signal.h>

namespace datadog {

namespace {

// Reports an exception that escaped a handler: the runner loop re-enters run() afterwards
// (Asio requires a throwing handler not to terminate the io_context's thread). Uses the
// daemon-wide "core" channel logger (doc 04).
void report_runner_exception(std::string_view what) {
	static component_logger logger = make_component_logger("core", core_log_level());
	BOOST_LOG_SEV(logger, severity::error) << "executor handler exception: " << what;
}

} // namespace

std::expected<std::size_t, std::string> resolve_thread_count(const config_params &core) {
	std::int64_t threads = 0;
	const auto found =
	    std::ranges::find_if(core, [](const auto &entry) { return entry.first == "threads"; });
	if (found != core.end()) {
		auto converted = convert<std::int64_t>(found->second);
		if (!converted) {
			return std::unexpected("core: key 'threads': " + converted.error());
		}
		threads = *converted;
	}
	if (threads < 0) {
		return std::unexpected("core: key 'threads': must be >= 0");
	}
	if (threads == 0) {
		const auto hardware = std::thread::hardware_concurrency();
		return std::clamp<std::size_t>(hardware, 1, kMaxAutoThreads);
	}
	return static_cast<std::size_t>(threads);
}

worker_pool::worker_pool(std::size_t thread_count) {
	if (thread_count == 0) {
		throw std::invalid_argument("worker_pool: thread count must be at least 1");
	}
	contexts_.reserve(thread_count);
	guards_.reserve(thread_count);
	for (std::size_t index = 0; index < thread_count; ++index) {
		const auto context = std::make_shared<boost::asio::io_context>();
		contexts_.push_back(context);
		guards_.emplace_back(boost::asio::make_work_guard(*context));
	}
}

worker_pool::~worker_pool() { stop(); }

void worker_pool::start() {
	if (running_.exchange(true)) {
		return;
	}
	threads_.reserve(contexts_.size());
	for (const auto &context : contexts_) {
		// The io_context is captured through its shared_ptr (doc 05 invariant 2). A handler
		// exception must not kill the worker thread permanently: report it and re-enter
		// run() (Asio requirement); a normal return means the pool was stopped.
		threads_.emplace_back([context] {
			for (;;) {
				try {
					context->run();
					break;
				} catch (const std::exception &error) {
					report_runner_exception(error.what());
				} catch (...) {
					report_runner_exception("unknown non-std exception");
				}
			}
		});
	}
}

void worker_pool::stop() {
	running_.store(false);
	for (auto &guard : guards_) {
		guard.reset();
	}
	for (const auto &context : contexts_) {
		context->stop();
	}
	for (auto &thread : threads_) {
		// Called from a handler on this very worker thread: joining the current thread would
		// throw std::system_error — only request the stop and leave the thread joinable; the
		// join happens on a later stop() from another thread (the daemon stops the pool from
		// the control/main thread, never from a worker).
		if (thread.joinable() && thread.get_id() != std::this_thread::get_id()) {
			thread.join();
		}
	}
	// Destroying a still-joinable std::thread would call std::terminate: only clear the vector
	// once every thread has been reaped.
	if (std::ranges::all_of(threads_,
	                        [](const std::thread &thread) { return !thread.joinable(); })) {
		threads_.clear();
	}
}

boost::asio::any_io_executor worker_pool::next_strand() {
	const auto index = next_.fetch_add(1, std::memory_order_relaxed) % contexts_.size();
	return boost::asio::make_strand(*contexts_.at(index));
}

control_plane::control_plane()
    : io_(std::make_shared<boost::asio::io_context>()), strand_(boost::asio::make_strand(*io_)),
      signals_(strand_), guard_(boost::asio::make_work_guard(*io_)) {
	signals_.add(SIGUSR1); // hot reload (doc 05)
	signals_.add(SIGTERM); // graceful shutdown
	signals_.add(SIGINT);  // graceful shutdown
}

control_plane::~control_plane() { stop(); }

void control_plane::start() {
	if (thread_.joinable()) {
		return;
	}
	// A handler exception must not kill the control thread permanently: report it and re-enter
	// run() (Asio requirement); a normal return means the plane was stopped.
	thread_ = std::thread([io_context = io_] {
		for (;;) {
			try {
				io_context->run();
				break;
			} catch (const std::exception &error) {
				report_runner_exception(error.what());
			} catch (...) {
				report_runner_exception("unknown non-std exception");
			}
		}
	});
}

void control_plane::stop() {
	guard_.reset();
	io_->stop();
	// Called from a handler on the control thread itself (e.g. the IPC shutdown command):
	// joining the current thread would throw std::system_error — only request the stop and
	// leave thread_ joinable; the join happens on a later stop()/destruction from another
	// thread, so the members are never destroyed while the runner is still unwinding.
	if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
		thread_.join();
	}
}

void launch_component(component_launch launch, component &comp) {
	// The completion handler runs on the component strand; the result is posted to the control
	// strand so global state is only ever touched there (doc 05). The stop signal is captured by
	// value: the coroutine's cancellation slot points into the signal's storage, so the signal
	// must stay alive until the coroutine frame (which holds this handler) is destroyed — the
	// capture is released exactly then, when the frame clears the slot (doc 05 invariant 2).
	const auto control_strand = launch.control_strand;
	const auto stop_signal = std::move(launch.stop_signal);
	auto on_component_done = [control_strand, stop_signal,
	                          on_complete = std::move(launch.on_complete)](
	                             const std::exception_ptr &error) mutable {
		boost::asio::post(control_strand, [error, on_complete = std::move(on_complete)] mutable {
			on_complete(error);
		});
	};
	// NOLINTNEXTLINE(misc-include-cleaner) — co_spawn is macro-declared, unmappable to its header
	boost::asio::co_spawn(
	    launch.component_strand, comp.run(),
	    boost::asio::bind_cancellation_slot(stop_signal->slot(), std::move(on_component_done)));
}

void post_component_stop(const boost::asio::any_io_executor &component_strand,
                         const std::shared_ptr<boost::asio::cancellation_signal> &stop_signal) {
	boost::asio::post(component_strand,
	                  [stop_signal] { stop_signal->emit(boost::asio::cancellation_type::all); });
}

} // namespace datadog
