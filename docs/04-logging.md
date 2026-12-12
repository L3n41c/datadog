# 04 — Logging

All logging in the project — daemon and plugins — goes through **Boost.Log**. Plugins never
write to `std::cout`/`std::cerr` directly.

## Severity

The core defines its own severity enum (so config files and IPC use stable names) in
`include/datadog/severity.hpp` (its own header because `common_config` in `config.hpp` holds a
`log_level` field; `logging.hpp` includes it):

```cpp
enum class severity : std::uint8_t { trace, debug, info, warning, error, critical };
std::string_view to_string(severity) noexcept;
std::optional<severity> parse_severity(std::string_view) noexcept;
std::ostream& operator<<(std::ostream&, severity);   // for Boost.Log formatters
```

## Non-blocking sinks

Requirement: in a fully asynchronous program, emitting a log record must never block the hot
path. Boost.Log is configured with **one `asynchronous_sink` per backend**, using an
`unbounded_fifo_queue` by default (enqueue never blocks; a dedicated feeding thread, created
with `start_thread = true`, drains the queue to the backend):

```cpp
using async_sink_t = boost::log::sinks::asynchronous_sink<
    boost::log::sinks::text_ostream_backend,           // or syslog_backend, text_file_backend
    boost::log::sinks::unbounded_fifo_queue>;

auto sink = boost::make_shared<async_sink_t>(boost::make_shared<backend_t>(...));
boost::log::core::get()->add_sink(sink);
```

`[core] log_queue: drop_on_overflow` switches to a `bounded_fifo_queue` (capacity 4096) +
a drop-on-overflow policy that discards records on overflow but counts them
(`dropped_log_count()`, reported by the IPC `status` command, doc 07), for environments
where unbounded memory growth is worse than losing logs. Either way the logging call itself
stays non-blocking.

On shutdown, after all components have stopped: `core->flush()` (waits until the queue is
drained), then `core->remove_all_sinks()`.

## Backends (selected at startup from `[core] log_target`)

| Target | Backend | Notes |
|---|---|---|
| `stderr` (development) | `text_ostream_backend` on `std::cerr`, `auto_flush(true)` | default when running in a terminal / under a debugger |
| `journald` (production, systemd service) | custom sink backend calling `sd_journal_sendv` (native protocol, see below); fallback: a small custom backend sending RFC3164 datagrams to `/dev/log`, then `stderr` | native protocol by default — structured fields, no text parsing; syslog input only when built without libsystemd or when the native socket is absent (containers) |
| `file:<path>` | `text_file_backend` opened in append mode, size-based rotation to `<path>.%N`, final rotation disabled, and a file-collector scan at startup (`scan_for_files(scan_matching)`) resumes the `%N` counter from existing archives | for exotic setups; a restart appends to the existing file, rotation preserves the history, and the active file is never renamed away at shutdown — the counter resume also guarantees a restart never overwrites an existing `<path>.N` archive |
| `syslog:<host>:<port>` | libboost_log's `syslog_backend` with `udp_socket_based` and `set_target_address(host, port)` | remote syslog server |

Severity → syslog level mapping (our six levels onto the eight syslog levels, used by the
remote syslog backend) is a `severity_mapper_type` lambda built from `syslog_priority()`.

### journald: native protocol (`sd_journal_send`) vs syslog socket

`sd_journal_send` talks the **native journal protocol** on `/run/systemd/journal/socket` and
is strictly richer than the syslog **input** socket `/dev/log` (the socket journald listens
on, normally a symlink to `/run/systemd/journal/dev-log`; note that
`/run/systemd/journal/syslog` is only journald's *forwarding output* to an external syslog
daemon, not an input):

| Capability | native (`sd_journal_send`) | syslog input (`/dev/log`) |
|---|---|---|
| Arbitrary structured fields (`COMPONENT=bar-prod`, `PLUGIN=bar`, `CODE_LINE=…`) | yes — stored as first-class indexed journal fields | no — only `PRIORITY`, `SYSLOG_IDENTIFIER`, `SYSLOG_PID`, `MESSAGE` (free text) |
| Queryable with `journalctl COMPONENT=bar-prod`, `journalctl -o json` | yes | only via `SYSLOG_IDENTIFIER`; everything else is buried in the message text |
| Message payload | binary-safe (newlines, NULs allowed in `MESSAGE=`) | line-based text |
| Trusted metadata (`_PID`, `_UID`, `_GID`, `_COMM`, `_SYSTEMD_UNIT` added by journald from the socket credentials, non-forgeable) | yes | yes |
| Dependency | libsystemd, from the host OS package `libsystemd-dev` (Linux only, CMake option `DATADOG_WITH_SYSTEMD`; deliberately NOT a vcpkg port) | none |

Decision: the production `journald` target is a **custom Boost.Log sink backend** (about a
hundred lines, implementing the formatted sink-backend `consume(record, message)` concept)
that extracts the record's attributes and calls `sd_journal_sendv` with `PRIORITY=<mapped
severity>`, `MESSAGE=<formatted message>`, `COMPONENT=<channel = component name>` (plus the
`CODE_FILE`/`CODE_LINE` fields the `sd_journal_sendv` macro adds automatically). The
fallback to the syslog input socket `/dev/log` is a small custom backend sending RFC3164
datagrams (PRI encodes the user facility: `<14>` for info, not the kernel-style `<6>`) over a
connected, **non-blocking** `AF_UNIX` datagram socket (a receiver that
stopped draining must never stall the feeding thread; the datagram is dropped on
`would_block`) — Boost 1.92's `syslog_backend` has no
unix-socket implementation (`syslog::native` is not compiled into the prebuilt library).
This `/dev/log` fallback is used when built without libsystemd (build option
`DATADOG_WITH_SYSTEMD=OFF`) or when the native journal socket is absent or unusable —
usability is probed at startup with a real `sd_journal_sendv` record, so a stale
`/run/systemd/journal/socket` also triggers the fallback. The backend reports whether the
datagram socket actually connected: if
`/dev/log` does not exist, or exists but refuses connections (e.g. a stale socket left by
a stopped syslog daemon), the daemon falls back to `stderr` and logs a warning — the
fallback is never installed on a socket that would silently drop every record.

Format (all backends): `[TimeStamp] [Severity] [Channel] Message`, where `Channel` is the
component name. `add_common_attributes()` registers `TimeStamp` and `LineID`.

## Per-component log level

Every config struct inherits `common_config::log_level` (a `config_atomic<severity>`, doc 03).
Each component creates its logger through the core helper:

```cpp
// core helper — each component calls this once at creation
auto logger = datadog::make_component_logger(component_name, cfg_.log_level);
// internally: sources::severity_channel_logger_mt<severity, std::string> with
// Channel = component_name, plus a "LogLevel" attribute implemented as a lazy
// attributes::function that reads the config_atomic on every extraction. The sink-side
// filter installed by start_logging() compares Severity >= LogLevel on every record, so
// changing log_level at runtime is hot. (Boost.Log >= 1.86 removed source-side logger
// filters, hence the LogLevel attribute + sink filter instead of logger.add_filter.)
```

Usage in plugin code: `BOOST_LOG_SEV(logger, severity::info) << "...";` (the channel comes
from the logger itself) — never block, never lock (the `_mt` logger is thread-safe, and the
sink is asynchronous anyway).

The daemon-wide default level comes from `[core] log_level`; a component's own `log_level`
parameter overrides it. Changing it at runtime (`datadogctl set <component> log_level debug`)
goes through the generic `field_view::set` path (doc 03) and takes effect on the next record —
no restart, no re-creation of the component.

## Core API (`include/datadog/logging.hpp`)

- `parse_log_target(spec)` / `to_string(log_target)` — parse/format `[core] log_target`
  (`stderr`, `journald`, `file:<path>`, `syslog:<host>[:<port>]`, default port 514).
- `logging_config_from_params(core_params)` — extracts `log_target`/`log_queue` from the
  parsed `[core]` section (other keys are ignored; they belong to other subsystems).
- `start_logging(logging_config)` — registers TimeStamp/LineID once, then installs one
  `asynchronous_sink` per backend with the queue policy from `log_queue`, and the sink-side
  `Severity >= LogLevel` filter on every sink.
- `stop_logging()` — `core->flush()` (drains every queue) then `remove_all_sinks()`.
- `dropped_log_count()` — records discarded by bounded (`drop_on_overflow`) queues since process
  start; reported by the IPC `status` command (doc 07).
- `make_component_logger(name, config_atomic<severity>&)` — the per-component logger above.
- `core_log_level()` — the daemon-wide default level atomic, initialized from
  `[core] log_level`.
- `syslog_priority(severity)` — severity → syslog priority mapping (LOG_DEBUG..LOG_CRIT).

## Rules for plugin authors

- Get the logger from `make_component_logger` in the constructor; store it in the component.
- Log at the appropriate severity; never log in a tight loop without rate limiting (YAGNI: add
  rate limiting only where a real risk exists).
- Errors that must reach the operator go to `error`/`critical`; per-event details to `debug`/`trace`.
