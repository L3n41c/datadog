# 05 — Execution model and lifecycle

Everything in the project is asynchronous and runs on **Boost.Asio**. Components never create
threads, never call blocking I/O, and never lock mutexes in their hot path.

## Executors

The daemon creates all executors and hands them to the components:

```text
worker pool                control plane
├── io_context × N          ├── io_context (1)
│   └── 1 thread each       │   └── 1 thread
│   └── work_guard          │   └── strand (serializes everything)
│   └── components assigned │       ├── signal_set (SIGUSR1/SIGTERM/SIGINT)
│       round-robin, each │       ├── IPC server (doc 07)
│       on its own strand │       └── component manager (doc 06)
└── (component hot paths)   └── (config reload, load/unload)
```

- `N` = `[core] threads`, or `min(hardware_concurrency, 16)` when `0` (auto).
- The pool follows the classic Asio `io_context_pool` pattern: one `io_context` per worker
  thread, each with a `make_work_guard` so `run()` does not exit prematurely.
- Each component is pinned to **one strand** (`boost::asio::make_strand(io)`) obtained
  round-robin from the pool. All handlers of a component — timers, sockets, posted callbacks,
  its `run()` coroutine — execute on that strand, so component code needs no internal locking
  (strand = serialized executor). The strand is passed to the plugin in
  `create_params::executor` as a type-erased `any_io_executor` (doc 02).
- The **control plane** is a separate `io_context` with a single thread. Everything that
  mutates global state — the plugin registry, the component manager, the IPC server, signal
  handling — is posted to its strand. A strand serializes individual handler invocations, so
  handler bodies run single-threaded without any explicit mutex — but a coroutine interleaves
  with other coroutines at every `co_await`. Lifecycle operations that suspend (e.g. waiting
  for a component to stop) must therefore serialize explicitly across the wait; see the state
  machine and shared completion wait in doc 06.

## Component execution

`component::run()` is a coroutine returning `boost::asio::awaitable<void>`. The manager
starts it with:

```cpp
asio::co_spawn(strand, component->run(),
    asio::bind_cancellation_slot(stop_signal->slot(),   // stop_signal is a shared_ptr (doc 06)
        [stop](std::exception_ptr e) {                  // completion handler: every exit path
            asio::post(control_strand, [stop, e] {      // completion processed on control strand
                if (e) { /* log the coroutine failure */ }
                stop->state = component_state::stopped;
                for (auto& w : std::exchange(stop->waiters, {})) w();  // broadcast (doc 06)
            });
        }));
```

Stopping a component = **posting the emission of the cancellation signal onto the component's
own strand**, then waiting for the coroutine to finish on the control strand. The emission
must be posted, not called directly from the control strand: Asio requires a cancellation
request to never run concurrently with the target operation's intermediate completion
handlers. The posted lambda captures the `shared_ptr<asio::cancellation_signal>` **by value**
(`asio::post(strand, [sig = entry.stop_signal] { sig->emit(); })`), so the signal stays alive
until the emission has actually run, even if the entry is erased first (e.g. `run()`
completed spontaneously before the emission executed). Completion is observed through the
completion handler above (not `asio::detached`, which provides no handler), which posts the
completion to the control strand and sets `stop->state = stopped` on every exit path —
including an exception escaping `run()`, which is logged — then broadcasts to all registered
waiters (doc 06). The component
must handle cancellation at every suspension point (Asio cancels timers/sockets
automatically; `co_await` points receive the cancellation). Destruction happens only after the
coroutine has completed, and the plugin library is unloaded only after destruction (doc 02).

These two operations are implemented once in `src/core/executors.{hpp,cpp}` and reused by the
manager (doc 06): `launch_component(component_launch, component&)` does the `co_spawn` with
`bind_cancellation_slot` and the posting completion handler, and `post_component_stop(strand,
signal)` does the posted emission. The completion handler also captures the stop signal's
`shared_ptr` by value: the coroutine's cancellation slot points into the signal's own storage,
so the signal must stay alive until the coroutine frame (which holds the handler) is destroyed —
the capture is released exactly when the frame clears the slot, so a `cancellation_signal` never
outlives nor predeceases its coroutine.

## Signals

An `asio::signal_set` on the control `io_context`:

| Signal | Action |
|---|---|
| `SIGUSR1` | re-read the config file and reconcile (hot reload, doc 06); **ignored once shutdown has started** (a reload queued behind the shutdown's FIFO gate could recreate components during teardown) |
| `SIGTERM`, `SIGINT` | graceful shutdown |

Signal handling is `async_wait` on the control strand — no async-signal-unsafe code.

## Startup sequence

1. Parse CLI (`--help`/`--version`/`--config`, Boost.Program_options — doc 07).
1. Read and parse the config file (doc 03) into a typed tree; validate `[core]`.
1. Initialize logging from `[core] log_target` / `log_queue` (doc 04).
1. Create the worker pool (N `io_context`s + threads) and the control `io_context` + thread.
1. Start the IPC server on the control strand (doc 07).
1. Register the `signal_set`.
1. Reconcile the config: for each section, load the plugin (Boost.Dll), validate parameters
   against the plugin schema, create the component, `co_spawn` its `run()` on its strand
   (doc 06).
1. Run the control `io_context` on the main thread; join worker threads at exit.

## Shutdown sequence

The daemon has a state `running → draining` (control strand only). `SIGTERM`/`SIGINT` or the
IPC `shutdown` command sets it **synchronously** before anything else:

1. Set `draining`: lifecycle-mutating IPC commands (`load`, `unload`, `reload`) are rejected
   from now on; read-only commands (`list`, `status`, `dump`, `get`, `schema`) are still
   answered (doc 07). This matters because already-accepted connections keep their own
   coroutine on the control strand and could otherwise interleave at a suspension point and
   start a component after the cancellation sweep.
1. Stop the IPC acceptor (no new connections) and unlink the socket file — established
   connections are unaffected (doc 07).
1. Drain in-flight manager operations, then stop the components: `co_await stop_all()`
   (doc 06) acquires the FIFO operation gate first, so every in-flight operation has fully
   finished before the sweep; the sweep itself posts the cancellation emission onto every
   component's strand and waits for all `run()` coroutines (completion observed via the
   `stop_state` broadcast — doc 06), destroys components in reverse creation order and
   releases plugins (unload `.so` at last component — doc 02).
1. Close every IPC connection socket and await their coroutines (`close_connections()` +
   `wait_connections_closed()`, doc 07), so no connection handler can interleave with the
   rest of the shutdown.
1. `core->flush()` then `remove_all_sinks()` (doc 04).
1. Stop and join all `io_context`s and threads (the main thread joins the control and worker
   threads; `run_daemon` in `src/datadogd/daemon.cpp` runs this whole sequence as one coroutine
   on the control strand, triggered exactly once by the first of SIGTERM/SIGINT/IPC `shutdown`,
   and re-runs `stop_all()` from the main thread before joining so the manager is empty even
   on an abnormal exit path — its destructor terminates otherwise, doc 06).

## Concurrency invariants

These invariants encode the lessons of the design reviews; apply them everywhere (daemon and
plugins). They are not optional style rules — violating one reintroduces a race.

1. **Actor model on the control strand.** All manager/registry/IPC state is mutated only on
   the control strand, and every state transition happens **synchronously, before any
   `co_await`**. A strand serializes handler invocations, not coroutine continuations: any
   operation that suspends (stop wait, reconcile, drain) goes through the FIFO operation queue
   (doc 06), never interleaves with another one.
1. **Shared RAII ownership at every boundary.** No raw pointers (`AGENTS.md`). Anything that
   crosses an asynchronous boundary or the `.so` boundary is kept alive by `shared_ptr`
   captured **by value** (e.g. the posted cancellation-emission lambda captures
   `shared_ptr<cancellation_signal>`), and plugin-descriptor callbacks are `std::function`.
1. **Memory ordering per field kind.** Scalar `std::atomic<T>` config fields: `relaxed`
   load/store. Shared-pointer-backed fields (`std::atomic<std::shared_ptr<const T>>`):
   `release` on store, `acquire` on load, so the published pointee is visible to readers.
1. **Broadcast, never channels, for multi-waiter completion.** Asio channels consume one
   message per receiver; completion is published as persistent state (`stop_state`) plus a
   waiter list that is invoked all at once on the control strand (doc 06).
1. **Never `dlclose` a plugin while one of its coroutine frames may still be alive.** When a
   `co_spawn`'d coroutine finishes, Asio's `~awaitable_thread` *posts* the coroutine frame's
   unwinding (destruction) onto the component executor — it does not run it inline, and the
   completion notification reaches the control strand *before* that post is even queued. The
   frame's code is instantiated inside the plugin `.so`, so unloading the library before that
   posted unwind executes jumps into unmapped memory (intermittent SEGV, pc == fault address).
   The manager therefore waits for **two sequential strand round-trips**
   (`wait_for_frame_unwind`: two `co_await post(strand, as_tuple(use_awaitable))` after the
   completion wait) before destroying the component and releasing the plugin handle (doc 06).
   Two round-trips — not one — because only the second is formally ordered after the unwind
   post: it is enqueued after the first round-trip executed on the component strand, and the
   unwind post was enqueued by the component thread no later than that, so on the FIFO strand
   the unwind always runs before the second round-trip. Additionally, the component's
   `stop_state` carries a `shared_ptr` to the plugin descriptor, so the `.so` stays mapped until
   the stop state — and the `exception_ptr` it may hold, whose type may be implemented in the
   plugin — is destroyed.

## Rules

- No `std::thread` anywhere except the pool/control runners created by the daemon. No
  `std::mutex` in component hot paths (strands serialize); the control plane needs none either.
- No blocking calls in handlers (`run()`, socket callbacks, timers). Long CPU work is chunked
  and re-posted.
- Runner threads wrap `io_context::run()` in an exception-recovery loop (catch `std::exception`
  and catch-all): a handler that throws is reported (core log channel) and `run()` is
  re-entered — a throwing handler must never permanently kill a worker or the control thread
  (Asio requirement). `stop()` called from a handler on the thread being stopped only requests
  the stop (the self-join is skipped); the join happens on a later `stop()` from another thread,
  so members are never destroyed while the runner is still unwinding.
- `datadogctl` is also fully Asio-based: it creates its own `io_context`, connects to the
  control socket with `local::stream_protocol`, `co_spawn`s one coroutine, and `run()`s until
  the response arrives.
