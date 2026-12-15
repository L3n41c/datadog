// src/core/logging.cpp
// Boost.Log wiring of the daemon (doc 04): one asynchronous, never-blocking sink per backend
// (stderr, journald, file, syslog) and per-component channel loggers whose level is read from
// a config_atomic on every record.

#include <datadog/logging.hpp>

#include <datadog/config.hpp>
#include <datadog/severity.hpp>

#include "detail/dev_log_backend.hpp"
#include "detail/log_formatters.hpp"
#include "detail/make_shared.hpp"

#include <boost/core/null_deleter.hpp>
#include <boost/log/attributes/attribute_name.hpp>
#include <boost/log/attributes/attribute_value_set.hpp>
#include <boost/log/attributes/function.hpp>
#include <boost/log/core/core.hpp>
#include <boost/log/core/record_view.hpp>
#include <boost/log/expressions/formatter.hpp>
#include <boost/log/keywords/auto_flush.hpp>
#include <boost/log/keywords/channel.hpp>
#include <boost/log/keywords/enable_final_rotation.hpp>
#include <boost/log/keywords/facility.hpp>
#include <boost/log/keywords/file_name.hpp>
#include <boost/log/keywords/open_mode.hpp>
#include <boost/log/keywords/rotation_size.hpp>
#include <boost/log/keywords/target.hpp>
#include <boost/log/keywords/target_file_name.hpp>
#include <boost/log/keywords/use_impl.hpp>
#include <boost/log/sinks/async_frontend.hpp>
#include <boost/log/sinks/basic_sink_backend.hpp>
#include <boost/log/sinks/bounded_fifo_queue.hpp>
#include <boost/log/sinks/frontend_requirements.hpp>
#include <boost/log/sinks/syslog_backend.hpp>
#include <boost/log/sinks/syslog_constants.hpp>
#include <boost/log/sinks/text_file_backend.hpp>
#include <boost/log/sinks/text_ostream_backend.hpp>
#include <boost/log/sinks/unbounded_fifo_queue.hpp>
#include <boost/log/sources/record_ostream.hpp>
#include <boost/log/sources/severity_feature.hpp>
#include <boost/log/utility/setup/common_attributes.hpp>
#include <boost/smart_ptr/shared_ptr.hpp>

#ifdef DATADOG_WITH_SYSTEMD
// <sys/uio.h> is the portable public header for struct iovec. On glibc it only forwards to
// bits/types/struct_iovec.h, which is what misc-include-cleaner maps the symbol to, so the
// cleaner reports the public header as unused and the use below as unprovided — both
// objectively inapplicable glibc mapping artifacts (AGENTS.md: local, named, justified).
#include <sys/uio.h> // NOLINT(misc-include-cleaner)
#include <systemd/sd-journal.h>
#endif

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

namespace datadog {
namespace {

namespace logging = boost::log;
namespace sinks = boost::log::sinks;
namespace keywords = boost::log::keywords;
namespace attrs = boost::log::attributes;

// Capacity of the bounded log queue used when [core] log_queue is drop_on_overflow (doc 04).
constexpr std::size_t kLogQueueCapacity = 4096;
// Size-based rotation of the file:<path> target (doc 04).
constexpr std::uintmax_t kLogRotationSize = 16ULL * 1024ULL * 1024ULL;
constexpr std::string_view kFilePrefix = "file:";
constexpr std::string_view kSyslogPrefix = "syslog:";
constexpr std::string_view kNativeJournalSocket = "/run/systemd/journal/socket";
constexpr std::string_view kDevLog = "/dev/log";
constexpr std::size_t kJournalFieldCount = 3;
constexpr std::uint32_t kMaxPort = 65535;
constexpr std::uint32_t kDigitBase = 10;

// Syslog (RFC3164) priorities, identical to the LOG_* macros of <syslog.h>.
constexpr int kPriorityDebug = 7;
constexpr int kPriorityInfo = 6;
constexpr int kPriorityWarning = 4;
constexpr int kPriorityError = 3;
constexpr int kPriorityCritical = 2;

[[nodiscard]] bool path_exists(std::string_view path) {
	std::error_code filesystem_error;
	return std::filesystem::exists(std::filesystem::path(path), filesystem_error);
}

// The sink-side level filter (doc 04): every record from a component logger carries a
// "LogLevel" attribute — a lazy function attribute that reads the component's config_atomic on
// every extraction — compared against the record's "Severity".
bool level_filter(const logging::attribute_value_set &values) {
	return detail::extract_attr<severity>(values, logging::attribute_name("Severity"),
	                                      severity::trace) >=
	       detail::extract_attr<severity>(values, logging::attribute_name("LogLevel"),
	                                      severity::trace);
}

/// Reports a backend exception raised on a sink's feeding thread. Without a handler the
/// exception would escape the thread and terminate the process (doc 04); the handler runs
/// inside the frontend's catch block, so `throw;` rethrows the backend's exception. It writes
/// to std::cerr directly — logging from inside the handler could recurse.
void report_backend_error() {
	try {
		throw;
	} catch (const std::exception &error) {
		std::cerr << "datadog: logging backend error: " << error.what() << '\n';
	} catch (...) {
		std::cerr << "datadog: logging backend error: unknown exception\n";
	}
}

/// Records discarded by bounded (drop_on_overflow) queues since process start, reported by the
/// IPC `status` command (doc 07). Relaxed: the counter is informational, not a synchronization
/// point. Function-local static so no non-const global exists (AGENTS.md).
std::atomic<std::uint64_t> &dropped_logs_counter() {
	static std::atomic<std::uint64_t> counter{0};
	return counter;
}

/// Overflow strategy of the bounded queue: count the discarded record (doc 04) and drop it,
/// same behavior as sinks::drop_on_overflow plus the counter read by dropped_log_count().
struct count_and_drop_on_overflow {
	template <typename LockT>
	static bool on_overflow([[maybe_unused]] const logging::record_view &record,
	                        [[maybe_unused]] LockT &lock) {
		dropped_logs_counter().fetch_add(1, std::memory_order_relaxed);
		return false; // discard the record
	}
	static void on_queue_space_available() {}
	static void interrupt() {}
};

/// Wraps a backend in an asynchronous sink (its own feeding thread drains the queue, so the
/// logging call itself never blocks) and registers it on the core (doc 04).
template <typename Backend>
void add_async_sink(const boost::shared_ptr<logging::core> &core,
                    const boost::shared_ptr<Backend> &backend, bool drop_on_overflow,
                    const logging::formatter &formatter) {
	if (drop_on_overflow) {
		using queue_type = sinks::bounded_fifo_queue<kLogQueueCapacity, count_and_drop_on_overflow>;
		const auto sink =
		    detail::make_shared<sinks::asynchronous_sink<Backend, queue_type>>(backend);
		sink->set_formatter(formatter);
		sink->set_filter(&level_filter);
		sink->set_exception_handler(&report_backend_error);
		core->add_sink(sink);
	} else {
		const auto sink =
		    detail::make_shared<sinks::asynchronous_sink<Backend, sinks::unbounded_fifo_queue>>(
		        backend);
		sink->set_formatter(formatter);
		sink->set_filter(&level_filter);
		sink->set_exception_handler(&report_backend_error);
		core->add_sink(sink);
	}
}

[[nodiscard]] boost::shared_ptr<sinks::text_ostream_backend> make_stderr_backend() {
	auto backend = detail::make_shared<sinks::text_ostream_backend>();
	backend->add_stream(boost::shared_ptr<std::ostream>(&std::cerr, boost::null_deleter()));
	backend->auto_flush(true);
	return backend;
}

/// Validates the file:<path> target (doc 04): the path must be absolute, and is canonicalized
/// (all ".." components resolved) so the actual log file location is explicit. The path comes
/// from the daemon's own configuration file — trusted, operator-controlled input — and this
/// validation makes that explicit.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
canonical_log_file_path(const std::string &path_text) {
	const std::filesystem::path input{path_text};
	if (!input.is_absolute()) {
		return std::unexpected("file: target must be an absolute path");
	}
	std::error_code filesystem_error;
	auto canonical = std::filesystem::weakly_canonical(input, filesystem_error);
	if (filesystem_error) {
		return std::unexpected("file: target is not a usable path: " + filesystem_error.message());
	}
	return canonical;
}

[[nodiscard]] boost::shared_ptr<sinks::text_file_backend>
make_file_backend(const std::filesystem::path &path) {
	// Append on open (a restart must not erase the previous log) and rotate to a distinct
	// "<name>.%N" file so the documented size-based rotation preserves the log history.
	// Final rotation is disabled: stopping the daemon must leave the active file in place
	// (renaming it away at destruction made the file look empty after a restart).
	auto backend = detail::make_shared<sinks::text_file_backend>(
	    keywords::file_name = path, keywords::target_file_name = path.string() + ".%N",
	    keywords::rotation_size = kLogRotationSize, keywords::open_mode = std::ios_base::app,
	    keywords::auto_flush = true, keywords::enable_final_rotation = false);
	// Resume the %N rotation counter from the archives already sitting next to the active
	// file: without this scan, a restart resets the counter to 0 and the next rotation would
	// rename the active file onto the existing "<path>.0", silently replacing that archive.
	backend->set_file_collector(sinks::file::make_collector(keywords::target = path.parent_path()));
	backend->scan_for_files(sinks::file::scan_matching);
	return backend;
}

/// Maps our six levels onto the eight syslog levels (doc 04), for the syslog backend's
/// set_severity_mapper.
[[nodiscard]] sinks::syslog_backend::severity_mapper_type make_syslog_severity_mapper() {
	return [](const logging::record_view &record) {
		switch (detail::record_severity(record)) {
		case severity::trace:
		case severity::debug:
			return sinks::syslog::debug;
		case severity::info:
			return sinks::syslog::info;
		case severity::warning:
			return sinks::syslog::warning;
		case severity::error:
			return sinks::syslog::error;
		case severity::critical:
			return sinks::syslog::critical;
		}
		std::unreachable();
	};
}

/// Remote syslog over UDP (syslog:<host>:<port>, doc 04), via libboost_log's syslog_backend.
[[nodiscard]] boost::shared_ptr<sinks::syslog_backend>
make_remote_syslog_backend(const log_target &target) {
	auto backend = detail::make_shared<sinks::syslog_backend>(
	    keywords::use_impl = sinks::syslog::udp_socket_based,
	    keywords::facility = sinks::syslog::user);
	backend->set_severity_mapper(make_syslog_severity_mapper());
	backend->set_target_address(target.detail, target.port);
	return backend;
}

#ifdef DATADOG_WITH_SYSTEMD
/// True when the native journal socket accepts records right now. Probed with a real
/// sd_journal_sendv: a stale socket file makes every later send fail with ECONNREFUSED,
/// which must be detected at startup so the /dev/log -> stderr fallback can take over.
[[nodiscard]] bool native_journal_socket_usable() {
	std::string probe = "MESSAGE=datadog journald backend probe";
	// NOLINTNEXTLINE(misc-include-cleaner) struct iovec comes from <sys/uio.h> above
	const iovec field{
	    .iov_base = probe.data(),
	    .iov_len = probe.size(),
	};
	return sd_journal_sendv(&field, 1) == 0;
}

/// journald backend: forwards each record to the native journal protocol on
/// /run/systemd/journal/socket with structured fields PRIORITY / MESSAGE / COMPONENT (doc 04).
/// sd_journal_sendv with explicit iovec lengths keeps MESSAGE binary-safe (embedded NULs
/// included); the sd_journal_sendv macro also adds CODE_FILE/CODE_LINE of this call site.
class journald_backend
    : public sinks::basic_formatted_sink_backend<
          char, sinks::combine_requirements<sinks::synchronized_feeding, sinks::flushing>::type> {
  public:
	static void consume(logging::record_view const &record, string_type const &message) {
		std::string priority_field =
		    "PRIORITY=" + std::to_string(syslog_priority(detail::record_severity(record)));
		std::string component_field = "COMPONENT=" + detail::record_channel(record);
		std::string message_field = "MESSAGE=" + message;
		const std::array<struct iovec, kJournalFieldCount> fields{
		    iovec{.iov_base = priority_field.data(), .iov_len = priority_field.size()},
		    iovec{.iov_base = component_field.data(), .iov_len = component_field.size()},
		    iovec{.iov_base = message_field.data(), .iov_len = message_field.size()},
		};
		(void)sd_journal_sendv(fields.data(), static_cast<int>(fields.size()));
	}
	void flush() {}
};
#endif

[[nodiscard]] std::expected<std::uint16_t, std::string> parse_port(std::string_view text) {
	if (text.empty()) {
		return std::unexpected("empty port");
	}
	std::uint32_t value = 0;
	for (const char digit : text) {
		if (digit < '0' || digit > '9') {
			return std::unexpected("port is not a number");
		}
		const auto digit_value = static_cast<std::uint32_t>(digit - '0');
		// Check before multiplying: value * kDigitBase + digit_value must not wrap uint32_t.
		if (value > (kMaxPort - digit_value) / kDigitBase) {
			return std::unexpected("port out of range");
		}
		value = (value * kDigitBase) + digit_value;
	}
	if (value == 0) {
		return std::unexpected("port out of range");
	}
	return static_cast<std::uint16_t>(value);
}

[[nodiscard]] std::expected<log_target, std::string> parse_syslog_target(std::string_view rest) {
	const auto colon = rest.rfind(':');
	auto host = std::string(colon == std::string_view::npos ? rest : rest.substr(0, colon));
	if (host.empty()) {
		return std::unexpected("syslog: target requires a host");
	}
	std::uint16_t port = kDefaultSyslogPort;
	if (colon != std::string_view::npos) {
		auto parsed_port = parse_port(rest.substr(colon + 1));
		if (!parsed_port) {
			return std::unexpected("syslog: " + parsed_port.error());
		}
		port = *parsed_port;
	}
	return log_target{.kind = log_target_kind::syslog, .detail = std::move(host), .port = port};
}

} // namespace

int syslog_priority(severity level) noexcept {
	switch (level) {
	case severity::trace:
	case severity::debug:
		return kPriorityDebug;
	case severity::info:
		return kPriorityInfo;
	case severity::warning:
		return kPriorityWarning;
	case severity::error:
		return kPriorityError;
	case severity::critical:
		return kPriorityCritical;
	}
	std::unreachable();
}

std::expected<log_target, std::string> parse_log_target(std::string_view spec) {
	const auto make_target = [](log_target_kind kind, std::string detail = {}) {
		return log_target{.kind = kind, .detail = std::move(detail), .port = kDefaultSyslogPort};
	};
	if (spec == "stderr") {
		return make_target(log_target_kind::stderr);
	}
	if (spec == "journald") {
		return make_target(log_target_kind::journald);
	}
	if (spec.starts_with(kFilePrefix)) {
		const auto path = spec.substr(kFilePrefix.size());
		if (path.empty()) {
			return std::unexpected("file: target requires a path");
		}
		return make_target(log_target_kind::file, std::string(path));
	}
	if (spec.starts_with(kSyslogPrefix)) {
		return parse_syslog_target(spec.substr(kSyslogPrefix.size()));
	}
	return std::unexpected("unknown log target '" + std::string(spec) + "'");
}

std::string to_string(const log_target &target) {
	switch (target.kind) {
	case log_target_kind::stderr:
		return "stderr";
	case log_target_kind::journald:
		return "journald";
	case log_target_kind::file:
		return std::string(kFilePrefix) + target.detail;
	case log_target_kind::syslog:
		return std::string(kSyslogPrefix) + target.detail + ":" + std::to_string(target.port);
	}
	std::unreachable();
}

std::expected<logging_config, std::string>
logging_config_from_params(const config_params &core_params) {
	logging_config config{};
	for (const auto &[key, value] : core_params) {
		if (key == "log_target") {
			if (!std::holds_alternative<std::string>(value)) {
				return std::unexpected("log_target: expected a string");
			}
			auto parsed = parse_log_target(std::get<std::string>(value));
			if (!parsed) {
				return std::unexpected("log_target: " + parsed.error());
			}
			config.target = std::move(*parsed);
		} else if (key == "log_queue") {
			if (!std::holds_alternative<std::string>(value)) {
				return std::unexpected("log_queue: expected a string");
			}
			const auto &queue = std::get<std::string>(value);
			if (queue == "unbounded") {
				config.drop_on_overflow = false;
			} else if (queue == "drop_on_overflow") {
				config.drop_on_overflow = true;
			} else {
				return std::unexpected("log_queue: expected 'unbounded' or 'drop_on_overflow'");
			}
		} else if (key == "log_level") {
			if (!std::holds_alternative<std::string>(value)) {
				return std::unexpected("log_level: expected a string");
			}
			const auto parsed_level = parse_severity(std::get<std::string>(value));
			if (!parsed_level) {
				return std::unexpected("log_level: unknown severity '" +
				                       std::get<std::string>(value) + "'");
			}
			config.level = *parsed_level;
		}
		// Other [core] keys (threads, socket, plugin_path, ...) belong to other subsystems.
	}
	return config;
}

component_logger make_component_logger(std::string_view component_name,
                                       config_atomic<severity> &log_level) {
	component_logger logger(keywords::channel = std::string(component_name));
	// Lazy attribute: evaluated on every extraction (i.e. by the sink filter on every record),
	// so a hot store to log_level is visible on the next record (doc 04).
	logger.add_attribute("LogLevel",
	                     attrs::make_function([&log_level] { return log_level.load_value(); }));
	return logger;
}

config_atomic<severity> &core_log_level() noexcept {
	static config_atomic<severity> level{severity::info};
	return level;
}

std::expected<void, std::string> start_logging(const logging_config &config) {
	static std::once_flag common_attributes_once;
	std::call_once(common_attributes_once, [] { logging::add_common_attributes(); });

	core_log_level().store_value(config.level);

	const auto core = logging::core::get();
	try {
		switch (config.target.kind) {
		case log_target_kind::stderr:
			add_async_sink(core, make_stderr_backend(), config.drop_on_overflow,
			               detail::make_text_formatter());
			break;
		case log_target_kind::file: {
			auto path = canonical_log_file_path(config.target.detail);
			if (!path) {
				return std::unexpected("log_target: " + path.error());
			}
			// Probe writability now: the backend opens the file lazily on the feeding thread,
			// where a failure could only be reported by the exception handler.
			{
				const std::ofstream probe(*path, std::ios_base::app);
				if (!probe) {
					return std::unexpected("log_target: cannot write to '" + path->string() + "'");
				}
			}
			add_async_sink(core, make_file_backend(*path), config.drop_on_overflow,
			               detail::make_text_formatter());
			break;
		}
		case log_target_kind::syslog:
			add_async_sink(core, make_remote_syslog_backend(config.target), config.drop_on_overflow,
			               detail::make_text_formatter());
			break;
		case log_target_kind::journald: {
			bool installed = false;
			std::string fallback;
#ifdef DATADOG_WITH_SYSTEMD
			// A present socket file is not enough: a stale or unreachable journal socket would
			// make every sd_journal_sendv fail silently, so probe it with a real record first.
			if (path_exists(kNativeJournalSocket) && native_journal_socket_usable()) {
				const auto backend = detail::make_shared<journald_backend>();
				// The journald backend reads Severity/Channel itself; MESSAGE is the bare
				// message (doc 04).
				add_async_sink(core, backend, config.drop_on_overflow,
				               detail::make_message_formatter());
				installed = true;
			}
#endif
			if (!installed) {
				// The socket path may exist yet refuse connections (e.g. a stale socket left by a
				// stopped syslog daemon): only install the /dev/log backend when it connected.
				if (path_exists(kDevLog)) {
					const auto backend = detail::make_shared<detail::dev_log_backend>(
					    std::filesystem::path{std::string(kDevLog)});
					if (backend->connected()) {
						add_async_sink(core, backend, config.drop_on_overflow,
						               detail::make_text_formatter());
						fallback = "syslog (/dev/log)";
						installed = true;
					}
				}
				if (!installed) {
					add_async_sink(core, make_stderr_backend(), config.drop_on_overflow,
					               detail::make_text_formatter());
					fallback = "stderr";
				}
				auto logger = make_component_logger("core", core_log_level());
				BOOST_LOG_SEV(logger, severity::warning)
				    << "log_target journald unavailable, falling back to " << fallback;
			}
			break;
		}
		}
	} catch (const std::exception &error) {
		// Backend setup can throw (e.g. syslog:<host> resolution in set_target_address);
		// report it as a configuration error instead of letting it escape start_logging.
		return std::unexpected(std::string("log_target: ") + error.what());
	}
	return {};
}

void stop_logging() {
	const auto core = logging::core::get();
	core->flush();
	core->remove_all_sinks();
}

std::uint64_t dropped_log_count() noexcept {
	return dropped_logs_counter().load(std::memory_order_relaxed);
}

} // namespace datadog
