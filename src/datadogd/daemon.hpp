// src/datadogd/daemon.hpp — the daemon run loop of datadogd (doc 05 startup/shutdown
// sequences). Internal to the datadogd executable (and its test), not installed.

#pragma once

#include <filesystem>

namespace datadog::daemon {

/// Runs the daemon: parses the config file, initializes logging, creates the worker pool and
/// control plane, starts the IPC server, reconciles the initial config, then blocks until the
/// shutdown sequence completes (SIGTERM/SIGINT or the IPC `shutdown` command, doc 05) and
/// returns the process exit code (0 on clean shutdown, 1 on startup failure).
[[nodiscard]] int run_daemon(const std::filesystem::path &config_file);

} // namespace datadog::daemon
