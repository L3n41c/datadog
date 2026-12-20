// include/datadog/logging.hpp
// Boost.Log-based logging for the daemon and all plugins (doc 04): per-component channel
// loggers with a hot-changeable level, and non-blocking asynchronous sinks (stderr, journald,
// file, syslog) selected from the [core] section of the configuration file.

#pragma once

#include <datadog/api.hpp>
#include <datadog/config.hpp>
#include <datadog/severity.hpp>

#include <boost/log/sources/severity_channel_logger.hpp>

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace datadog {

/// Default UDP port of a remote syslog server (doc 04).
inline constexpr std::uint16_t kDefaultSyslogPort = 514;

/// Per-component logger: a thread-safe severity+channel logger whose Channel attribute is the
/// component name (doc 04). Created once per component by make_component_logger().
using component_logger = boost::log::sources::severity_channel_logger_mt<severity, std::string>;

/// Sink target kinds of the [core] log_target parameter (doc 04).
enum class log_target_kind : std::uint8_t { stderr, journald, file, syslog };

/// Parsed [core] log_target value: `stderr`, `journald`, `file:<path>` or `syslog:<host>:<port>`
/// (doc 04). `detail` holds the file path or the syslog host; `port` the syslog UDP port.
struct log_target {
	log_target_kind kind = log_target_kind::stderr;
	std::string detail;                      ///< file path or syslog host
	std::uint16_t port = kDefaultSyslogPort; ///< syslog UDP port
};

/// Parses a log_target spec ("stderr", "journald", "file:<path>", "syslog:<host>[:<port>]").
[[nodiscard]] DATADOG_API std::expected<log_target, std::string>
parse_log_target(std::string_view spec);

/// Inverse of parse_log_target: the canonical textual form of a log target.
[[nodiscard]] DATADOG_API std::string to_string(const log_target &target);

/// Logging-related part of the reserved [core] section (doc 04).
struct logging_config {
	log_target target;               ///< log_target, defaults to stderr
	bool drop_on_overflow = false;   ///< log_queue: unbounded (false) or drop_on_overflow (true)
	severity level = severity::info; ///< log_level, applied to core_log_level() by start_logging
};

/// Extracts the logging keys (log_target, log_queue, log_level) from the parsed [core]
/// parameters. Keys of other subsystems (threads, socket, plugin_path, ...) are ignored here.
[[nodiscard]] DATADOG_API std::expected<logging_config, std::string>
logging_config_from_params(const config_params &core_params);

/// Maps a severity to a syslog priority (LOG_DEBUG..LOG_CRIT); used by the journald and syslog
/// backends (doc 04).
[[nodiscard]] DATADOG_API int syslog_priority(severity level) noexcept;

/// Creates the logger of one component: Channel = component name, plus a "LogLevel" attribute
/// that reads log_level on every record, so a hot change of log_level takes effect on the next
/// record (doc 04). The sink-side filter installed by start_logging compares Severity against
/// LogLevel. log_level must outlive the returned logger (it is a field of the component's
/// configuration, which must therefore be declared before the logger in the component).
[[nodiscard]] DATADOG_API component_logger
make_component_logger(std::string_view component_name, config_atomic<severity> &log_level);

/// The daemon-wide default log level, initialized from [core] log_level (doc 04).
[[nodiscard]] DATADOG_API config_atomic<severity> &core_log_level() noexcept;

/// Installs the sinks on the Boost.Log core: one asynchronous sink per backend selected by
/// config.target (stderr; journald with a native-syslog-then-stderr fallback; file:<path>;
/// syslog:<host>:<port>), each with an unbounded or bounded+drop_on_overflow queue chosen by
/// config.drop_on_overflow, so emitting a record never blocks the hot path (doc 04).
[[nodiscard]] DATADOG_API std::expected<void, std::string>
start_logging(const logging_config &config);

/// Drains every queue (flush) and removes all sinks; call once, after all components have
/// stopped (doc 04).
DATADOG_API void stop_logging();

/// Total number of log records discarded by bounded (drop_on_overflow) queues since process
/// start (doc 04); reported by the IPC `status` command (doc 07).
[[nodiscard]] DATADOG_API std::uint64_t dropped_log_count() noexcept;

} // namespace datadog
