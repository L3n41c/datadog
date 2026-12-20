# 07 — IPC control plane and datadogctl

`datadogctl` sends commands to the running `datadogd` daemon and prints the responses.

## Transport

- **Unix stream socket** (`boost::asio::local::stream_protocol`), path from `[core] socket`
  (default `/run/datadog/datadog.sock`), created with permissions `0660` (owner root, group
  `datadog`).
- **Authorization is done by the socket file permissions only** (owner root, group `datadog`):
  no application-level authentication.
- **Audit logging via `SO_PEERCRED`**: at accept time, the server calls
  `getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len)` on the accepted socket, which on Linux
  fills a `struct ucred { pid_t pid; uid_t uid; gid_t gid; }`. The uid is resolved to a user
  name (`getpwuid_r`) and attached to the connection. Every command received is then logged on
  a dedicated `audit` channel, e.g.:
  `audit: cmd=set component=bar-prod key=log_level value=debug from user=root uid=0 pid=4242 gid=0`
  so the journal answers precisely "who sent this command" (`journalctl COMPONENT=audit` with
  the native backend, doc 04).
- The server runs on the **control io_context** (doc 05): one `acceptor`, one `co_spawn`'d
  coroutine per connection, `async_read_until('\n')` for requests, `async_write` for responses.

## Protocol

Newline-delimited JSON (Boost.JSON) — one request per line, one response per line:

```json
{"id": 1, "cmd": "set", "args": {"component": "bar-prod", "key": "log_level", "value": "debug"}}
{"id": 1, "ok": true, "result": null}
{"id": 2, "ok": false, "error": {"code": "unknown_component", "message": "no component named 'baz'"}}
```

- `value` in `set`/`load` args is a **string** parsed with the same Spirit X3 value grammar as
  the config file (doc 03), so `20s`, `https://example.org`, `true`, `42` are typed correctly.
- Responses are single-line JSON (`serialize` with default options); `dump` results are
  pretty-printed client-side by `datadogctl`.

## Commands

Implemented as a **Command pattern**: a map from command name to a `command` object with
`execute(args) -> awaitable<json::value>`, all running on the control strand and delegating to
the component manager (doc 06):

| Command | Args | Result |
|---|---|---|
| `list` | — | array of `{component, plugin, state}` |
| `status` | — | daemon info: version, uptime, plugin count, dropped log count |
| `schema` | `plugin` | the plugin's config schema (field names, types, defaults) |
| `dump` | `component` optional | config of one component, or of all, as a JSON object |
| `get` | `component`, `key` | one parameter value |
| `set` | `component`, `key`, `value` | apply one parameter at runtime (hot, atomic store) |
| `load` | `plugin`, `params` (object) | instantiate a new component now |
| `unload` | `component` | stop and destroy a component (unloads the plugin if last) |
| `reload` | — | re-read the config file and reconcile (same as `SIGUSR1`) |
| `shutdown` | — | graceful shutdown (same as `SIGTERM`) |

While the daemon is `draining` (shutdown in progress, doc 05), lifecycle-mutating commands
(`load`, `unload`, `reload`, `set`, and a second `shutdown`) are rejected with error code
`shutting_down`; read-only commands (`list`, `status`, `schema`, `dump`, `get`) remain
available until the control `io_context` stops. Note that stopping the acceptor alone is not
enough: each accepted connection has its own coroutine on the control strand, which could
otherwise interleave during the shutdown's asynchronous waits and mutate the lifecycle. The
`shutdown` command sets `draining` **synchronously** when it is dispatched (before any
suspension, doc 05 invariant 1); the daemon's shutdown sequence is only *triggered* after its
response line has been written, so the client always receives the `ok` response.

## datadogctl

CLI built with **Boost.Program_options** (subcommands mapped to the commands above), fully
Asio-based client (doc 05):

```text
datadogctl [--socket <path>] list
datadogctl dump [component]
datadogctl schema <plugin>
datadogctl get <component> <key>
datadogctl set <component> <key> <value>
datadogctl load <plugin> [key: value ...]   # `name: <value>` selects the component name
datadogctl unload <component>
datadogctl reload
datadogctl status
datadogctl shutdown
```

Exit code `0` on `ok: true`, `1` on error (message printed to stderr). `list` prints a table;
`dump` and `schema` print pretty-printed JSON (2-space indent, client-side — Boost.JSON's
`serialize` is single-line only); a string `get` result is printed bare, a `null` result as
`ok`, anything else compact.

## datadogd command line

Boost.Program_options, nothing more:

```text
datadogd --help
datadogd --version
datadogd --config=<CONFIG_FILE>     # default /etc/datadog/datadog.conf
```

A bare `--help` or `--version` (the only argument) is answered by an early fast path before
Boost.Program_options runs (`early_flag_of`), so the MSan smoke tests never call into the
uninstrumented `libboost_program_options` (docs/08).

All business configuration lives in the config file, never on the command line. Positional
arguments are rejected.

## Implemented API (`include/datadog/ipc.hpp`)

- Protocol: `ipc_request {id, cmd, args}` / `ipc_response {id, ok, result, error}` /
  `ipc_error {code, message}`, with `parse_request` / `serialize_request` and
  `parse_response` / `serialize_response` (single-line JSON, Boost.JSON). Wire error codes:
  `bad_request` (malformed line), `bad_response` (client side), `unknown_command`,
  `shutting_down`, `io_error` (client-side transport), `internal`, `invalid_config` (reload
  parse error with line:column) and the `manager_error_code` names of doc 06.
- `command` interface (Command pattern) with a `kind()` (`read_only` / `mutating` /
  `shutdown`) that drives the draining rejection, and `command_registry` (name →
  `shared_ptr<const command>`). `make_ipc_commands(manager, config_path, started_at)` builds
  the ten commands; all run on the control strand and delegate to the component manager.
- `ipc_server` (control strand only): `start()` binds with permissions 0660 and group `datadog`
  (best-effort `chown` to the `datadog` group, so the group is correct even when the daemon's
  primary group is not `datadog`), creating the parent directory. An existing socket file is probed
  with a connect first: if a live daemon answers, startup is refused; only a stale socket (connect
  refused) is removed — and only when it is a real socket, never a symlink. `stop_accept()`
  closes the acceptor **and unlinks the socket file** (established connections are unaffected),
  `close_connections()` + `wait_connections_closed()` drain the per-connection coroutines,
  `set_draining()` / `draining()`. One coroutine per connection (`async_read_until('\n')` /
  `async_write`); an accepted `shutdown` triggers the shutdown callback after the response write
  has been attempted, even if the write failed. SO_PEERCRED via `query_peer_credentials`
  (non-blocking); the uid → user-name lookup (`lookup_user_name`, getpwuid_r) runs on a worker
  strand, never on the control strand (doc 05).
- `ipc_client` (used by `datadogctl` and the tests): one `call(cmd, args)` coroutine on the
  caller's executor — connect, write one request line, read one response line.
- `socket_path_from_params(core)`: the `[core] socket` key with default
  `/run/datadog/datadog.sock` (`kDefaultSocketPath`).
- `datadog::testing::ipc_test_client.hpp` (test-only, not installed): `ipc_call()` and
  `raw_exchange()` helpers shared by `test_datadog_core` and `test_datadogd`.

Audit: every received command is logged at `info` on the dedicated `audit` channel
(`make_component_logger("audit", ...)`) as
`cmd=<cmd> <key>=<value>... from user=<name> uid=<uid> pid=<pid> gid=<gid>` (string argument
values bare, others serialized), so `journalctl COMPONENT=audit` answers "who sent this
command" with the native backend (doc 04). The audit channel's threshold is **pinned at
`info`** and does not follow `[core] log_level`: the audit trail must survive even when core
diagnostics are filtered at `warning` or above.

`status` result: `{version, uptime_seconds, components, plugins, dropped_logs}` —
`dropped_logs` is the count of records discarded by bounded (`drop_on_overflow`) log queues,
`dropped_log_count()` (doc 04). `load` result: `{component: <name>}`; `reload` result:
`{created, updated, removed, errors}` (the `reconcile_report` of doc 06); `set` / `unload` /
`shutdown` return `null`.

Sources: `src/core/ipc.cpp` (protocol, registry, peer credentials), `src/core/ipc_server.cpp`
(server, accept/serve/dispatch, audit), `src/core/ipc_commands.cpp` (the ten commands),
`src/core/ipc_client.cpp` (client). `datadogd` is `src/datadogd/{main,cli,daemon}.cpp` (CLI parse
and the doc 05 startup/shutdown sequences), `datadogctl` is `src/datadogctl/{main,cli}.cpp`.
