# Phase 3A runtime lifecycle

## Runtime states and results

`LayraRuntime` now exposes a synchronized state snapshot and structured execution result. Valid transitions are:

```text
Idle -> Loading
Loading -> Initializing | Stopping | Stopped | Failed
Initializing -> Running | Stopping | Stopped | Failed
Running -> Stopping | Stopped | Failed
Stopping -> Stopped | Failed
Stopped | Failed -> Loading
```

An operation reserves `Loading` synchronously before work starts. A second `Run` or `StartAsync` while the runtime is active is rejected. `RunDetailed` and `StartAsync` report `GuestReturned`, `GuestRequestedExit`, `CooperativelyCancelled`, `ExecutableLoadFailure`, `InitializerFailure`, `UnsupportedOperation`, `GuestException`, `HostBackendFailure`, and a task-level `ShutdownTimeout`. The legacy `Run` API remains available; load errors still throw and guest dispatch results remain `OrbisGen2Result` values.

The guest process-exit callback is now a trap handled by the backend, so a guest request to exit is distinguishable from returning through the host sentinel. Unsupported imports are recorded even if guest code later returns. This reports the observed unsupported operation and does not claim that a title completed successfully.

## Async execution, cancellation, and shutdown

The GUI starts execution with `StartAsync` and polls the thread-safe runtime/task snapshots from its SDL/ImGui thread. It never calls guest `Run` during rendering. Launch controls are disabled while a run is active; a concurrent API request is rejected.

The async task's worker closure retains a `shared_ptr<LayraRuntime>` until execution finishes. Its thread-local dispatcher owns a backend, which owns the active guest-worker mapping, saved Windows start context, HLE import map, and VEH registration. The synchronous native backend waits for the guest worker before returning, clearing the active thread mapping, and releasing its borrowed `CpuContext`. Guest stacks and process memory remain in `NativeVirtualMemory`, owned by the runtime, until the last runtime reference is gone.

Stop requests set a shared atomic token and are idempotent. The runtime checks it after loading and between initializers; the dispatcher checks before launch; the backend checks at HLE import traps and the host-return sentinel. `CpuContext::IsCancellationRequested()` is available to HLE handlers that implement a cancellable wait. No current HLE export performs a blocking wait. An arbitrary native guest loop with no HLE call, exception, or return cannot observe the token.

If `WaitFor` expires after a stop request, the task reports `ShutdownTimeout` and the runtime stays `Stopping`. It does not free memory or force the worker to exit. The normal GUI close policy requests stop and keeps the responsive window open until guest execution reaches a cooperative boundary. If a task handle is destroyed while still active, it requests stop and detaches; the worker's captured runtime keeps all in-use resources alive until it returns. GUI shutdown itself waits up to 1.5 seconds before its destructor fallback.

The unresponsive-guest regression runs only in a child process. It confirms timeout reporting and runtime retention, then exits the child while synthetic native guest code is still spinning. CTest supervises the parent test with a 15-second timeout. The main test process is never asked to terminate an unresponsive native guest thread.

Hard execution bounds cannot be added safely to direct native execution by a counter in the current backend. Future options are an interpreted/recompiled backend with instruction-boundary accounting, or a separate worker process that can be terminated without corrupting the GUI process. Process isolation is the stronger boundary for arbitrary native code.

## Phase 3B and 3C ownership boundaries

- **Process/runtime:** owns guest address space, filesystem/services, HLE registry, and the base executable session. The HLE registry remains frozen and process-owned for the runtime lifetime.
- **Module:** should own its `SelfImage`, mapped regions, dependency edges, relocations, and module initializer state. A module must remain loaded while any guest thread, callback, or relocation target can reference it.
- **Guest thread:** should own its guest CPU context, native worker, stack, cancellation state, thread-specific TLS block, and callback return context. Resources are released only after its native worker is signaled complete.
- **Module initializers:** must run after dependencies are resolved and mapped, with deterministic dependency order. Unload/finalization must wait until no active guest thread can execute module code.
- **TLS:** Phase 3C should allocate a per-guest-thread block, copy each loaded module's TLS template, assign module IDs/offsets, initialize the thread control block, and release blocks only after guest-thread termination. Current FS/GS setup is only a minimal process entry scaffold.
- **Callbacks:** future host-to-guest callbacks need a runtime-owned dispatcher that pins the target module and guest thread context for the callback duration. Callback and module unload synchronization are not implemented here.

No PRX dependency loading or complete guest TLS implementation was added in Phase 3A.

## Current execution limits

The backend executes x64 guest instructions directly on Windows. Cooperative stops work at dispatcher/HLE/exception/return boundaries only. Guest code that loops forever without reaching one can remain in `Stopping`; the application reports that state and preserves the worker's runtime resources. Linux execution, YMM/extended state transfer, full guest ABI marshalling, and native process isolation remain future work.
