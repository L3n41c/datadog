# 06 — Component manager and hot reload

The **component manager** is the single generic engine that creates, updates, and destroys
components. It is used by all three entry points — initial config load, `SIGUSR1` reload, and
IPC commands from `datadogctl` — so behavior is identical in every context (doc 05).

## State

```cpp
enum class component_state { running, stopping, stopped };  // control strand only

// Persistent completion state, shared by all lifecycle waiters. Asio channels do NOT
// broadcast (each message is consumed by a single receiver), so completion is broadcast
// explicitly: the co_spawn completion handler (doc 05) stores the result, sets
// state = stopped, and invokes every registered waiter. Waiters hold a shared_ptr to this
// struct, so its lifetime extends through the last waiter.
struct stop_state {
    component_state state = component_state::running;  // execution state, control strand only
    // Removal ownership, tracked INDEPENDENTLY of the execution state: set synchronously on
    // the control strand by the operation that claims the removal; the completion handler
    // never touches it. This survives the stopping -> stopped transition.
    bool has_removal_owner = false;                    // control strand only
    std::exception_ptr result;                         // set once, at completion (nullptr = clean)
    std::vector<std::function<void()>> waiters;        // control strand only
};

struct component_entry {
    std::string component_name;                       // unique, from "name" or <plugin>#<n>
    std::string plugin_name;
    std::shared_ptr<const plugin_descriptor> descriptor;  // keeps the .so refcounted (doc 02)
    std::unique_ptr<component> object;
    boost::asio::any_io_executor strand;
    // Shared ownership: the posted emission lambda (below) captures it by value, so the signal
    // stays alive until the posted emission has actually run, even if this entry is erased
    // first (e.g. run() completed spontaneously before the emission executed).
    std::shared_ptr<asio::cancellation_signal> stop_signal =
        std::make_shared<asio::cancellation_signal>();
    std::shared_ptr<stop_state> stop = std::make_shared<stop_state>();
    std::uint64_t sequence = 0;  // creation order, for the reverse-order shutdown sweep (doc 05)
};

class component_manager {
    plugin_registry registry_;
    std::map<std::string, component_entry> components_;  // keyed by component name
    // all methods are invoked on the control strand only
};
```

A strand serializes handler invocations, not coroutine continuations across `co_await`
(doc 05). Two IPC connections unloading the same component, or a reload overlapping an
unload, would therefore interleave while the first operation waits for `run()` to finish, and
both could destroy and erase the same entry. To prevent this, lifecycle operations follow an
ownership rule (one of the concurrency invariants of doc 05): the operation that transitions
the entry `running → stopping` — done
**synchronously, before any suspension** — sets `has_removal_owner` and is the sole removal
owner; any other operation that finds the entry `stopping`, or `stopped` with an owner, only
registers a waiter on the same `stop` state and resumes when completion is broadcast. Only the
owner destroys the component, erases the entry, and calls `registry_.release(plugin)`.

## Operations (all posted to the control strand)

A strand serializes handler invocations, not coroutine continuations across `co_await`: two
overlapping `reconcile`s could interleave during their stop waits and end in a state matching
neither requested config (per-entry removal ownership prevents double destruction, but not
this). Complete manager operations are therefore **serialized through a FIFO operation queue
on the control strand**: an operation holds the queue until it has fully finished — including
all its asynchronous stop waits — and the next operation starts only then. Per-entry removal
ownership (above) remains as a second guard.

- `load_config_file(path) -> awaitable<expected<reconcile_report, config_error>>` — read the
  file on a **worker** strand via `co_spawn` (doc 05: no blocking calls on the control
  executor; regular files cannot be registered with epoll and Asio's file API is compiled out
  with io_uring, so the worker does a plain `ifstream` read), resume on the control strand,
  parse (doc 03), then `reconcile`. Read failures (including file-buffer exceptions, e.g.
  reading a directory) are translated into the returned `config_error`, never thrown. Atomic
  with respect to parse errors: a file that fails to parse leaves the running components
  untouched.
- `reconcile(config_tree) -> awaitable<reconcile_report>` — diff against current components by
  component name:
  - **new component** → `registry_.load(plugin)` (Boost.Dll `dlopen` if not already loaded),
    build config from params + schema defaults, `descriptor->create(...)`, store entry,
    `co_spawn` `run()` on the component strand; if any step fails, the plugin is released
    again when no live component uses it (on-demand lifetime, doc 02) and only that component
    is reported in `errors`;
  - **existing component, changed params** → **atomic per component**: the target value of
    every schema field (the section's param, or the schema default when the key is absent —
    doc 03, so a reload converges to the same config as a fresh load) is first validated
    through `field_view::validate`; only when ALL validate are they committed through
    `field_view::set` (atomic store — hot, doc 03). One bad key changes nothing and is
    reported in `errors`. If the section's plugin name changed (same component name, different
    plugin), the replacement is built and validated FIRST and the old entry is removed only
    after the build succeeded — the old config keeps running on failure;
  - **removed component** → branch on `stop->state` **and** `stop->has_removal_owner`:
    - `running` (no owner yet) → transition synchronously to `stopping`, set
      `has_removal_owner = true`, become the removal owner: post the cancellation emission onto
      the component's strand, capturing the signal by value so it outlives the entry —
      `asio::post(strand, [sig = entry.stop_signal] { sig->emit(); })` — then wait for the
      broadcast completion; on completion, destroy
      the component, erase the entry, `registry_.release(plugin)` (unloads the `.so` when it was
      the last component of that plugin);
    - `stopping`, or `stopped` **with** an owner (a removal is already in progress) → only
      register a waiter on `stop` — never destroy or erase twice;
    - `stopped` **without** an owner (the coroutine finished spontaneously, normally or by
      exception, and the completion handler already broadcast) → claim removal ownership
      immediately and synchronously (`has_removal_owner = true`, no wait needed), then destroy,
      erase, `registry_.release(plugin)`.

    Waiter registration rule: if `stop->state` is already `stopped` when a waiter registers, the
    waiter is invoked immediately; otherwise it is appended to `stop->waiters` and invoked at
    broadcast. Removal ownership is independent of the execution state (`has_removal_owner`,
    set synchronously on the control strand; the completion handler never touches it), so only
    the removal owner ever destroys/erases/releases and overlapping operations cannot
    double-remove an entry.
- `load_component(plugin, params, explicit_name?)` / `unload_component(component_name)` /
  `set_param(target, value)` / `get_param(target)` / `dump(component_name?)` / `list()` /
  `schema(plugin)` / `stop_all()` — the primitives behind the IPC commands (doc 07).
  `set_param` parses the value string with the same Spirit X3 value grammar as the config file
  (doc 03). `stop_all()` stops every component in reverse creation order (shutdown sweep,
  doc 05).

## Implemented API (`include/datadog/component_manager.hpp`)

The lifecycle operations above are **coroutines** (`boost::asio::awaitable<...>`) that must be
awaited on the control strand; each one first acquires the FIFO operation gate
(`detail::operation_gate`) and holds it until it has fully finished, including all its
asynchronous stop waits. The read-only queries (`list`, `get_param`, `dump`, `schema`) never
suspend and are plain synchronous functions, also control-strand only. `set_param`/`get_param`
address a parameter through a `param_address { component, key }` struct rather than two
same-typed parameters, so they cannot be swapped silently. Arguments of the suspending
operations are **owned** (`std::string`, `std::filesystem::path`, owned `param_address`): they
are copied into the coroutine frame and the frame may suspend for an arbitrary time, so
non-owning views would dangle (doc 05). The destructor terminates the process
(`std::terminate`, not an `assert` which NDEBUG would compile out) when the manager is not
empty: `co_await stop_all()` must run first (doc 05 shutdown sequence). Automatic component
names `<plugin>#<n>` probe successive `n` until the name is free (counting live components would
collide after a hole). Lifecycle operations are never cancelled mid-flight: the daemon drains
in-flight operations before stopping the control `io_context` (doc 05 shutdown step 3), and a
queued gate waiter whose coroutine is destroyed is skipped by the gate's `release()` so the
FIFO can never be transferred to a dead coroutine.

The manager is constructed with a strand factory (wired to `worker_pool::next_strand()`,
doc 05), the control strand, and the resolved plugin search path (doc 02) — it never touches
the worker pool type directly, so the public header stays free of internal headers (doc 08).

Failures are reported as `manager_error { code, message }` with `code` one of
`unknown_component`, `unknown_plugin`, `duplicate_component`, `invalid_config`,
`invalid_value`, `unknown_key`. A `reconcile` returns a `reconcile_report { created, updated,
removed, errors }`: per-component failures (plugin load, schema validation of a new section,
an unknown key or a type mismatch on an updated one) are collected in `errors` and only that
component is skipped — the rest of the config still applies.

Reconcile is **atomic with respect to parse errors**: if the new file fails to parse or to
validate, nothing changes, the error (with line/column) is logged and returned to the caller
(`SIGUSR1` → logged; IPC `reload` → error response). If a plugin fails to load or a component
fails to start, only that component is skipped; the rest of the config still applies, and the
failure is reported. The reserved `[core]` section (doc 03) is **read once at daemon startup**
(logging, thread count, plugin search path, socket — doc 05 startup sequence): reconcile only
diffs component sections, and a `[core]` section present in a reloaded file is logged and
ignored.

Before an entry is destroyed and its plugin handle released, the manager awaits the component's
completion **and then a strand round-trip** (`wait_for_frame_unwind`, doc 05 invariant 5): Asio
posts the coroutine frame's unwinding to the component strand when the `co_spawn` completion
handler is destroyed, and the frame's code lives in the plugin `.so` — releasing the plugin
before that unwind runs would jump into unmapped memory. The plugin handle is released only
when the last component of that plugin is gone.

## Component naming

- If the section has a `name` parameter, that is the component name.
- Otherwise the component name is `<plugin>#<n>`, `n` = 0-based occurrence of that plugin in
  the file. Example: the two `[bar]` sections without `name` become `bar#0` and `bar#1`.
- Component names are unique across the whole config; a collision is a config error.
- `parse_config` (doc 03) derives the name and stores it in `config_section::component_name`
  (removing the `name` parameter from `params`), and already rejects collisions with
  line/column — the manager only consumes `component_name`.

## Hot reload example

`kill -USR1 <pid>` (or `datadogctl reload`) re-reads the file:

```ini
[bar]
name: bar-prod
log_level: debug        # changed: info -> debug, applied live via atomic store
bar_A: https://example.org
bar_B: 20s
```

`bar-prod` keeps running with the new level; a removed section is stopped and destroyed; a new
section is created, loading its plugin on demand. Plugins that are no longer referenced are
unloaded (`dlclose` via Boost.Dll refcount, doc 02).
