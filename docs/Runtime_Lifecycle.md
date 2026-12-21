# Runtime lifecycle stabilization (Phase 2.1)

## Finding

The isolated Debug loader test reproduced a native access violation after the synthetic executable had returned. Windows Debugging Tools (`cdb`) captured:

- Exception: `0xC0000005` (access violation), read from `0xFFFFFFFFFFFFFFFF`.
- Faulting instruction: `mov qword ptr [rax], 0` in MSVC `std::_Container_base12::_Orphan_all_unlocked_v3`; `RAX` was `0xCCCCCCCCCCCCCCCC`.
- Faulting instruction address in that run: `0x00007FF7AFAFCC6B`.
- Faulting address: `0xFFFFFFFFFFFFFFFF`. The remaining captured GPRs were `RBX=0`, `RCX=0`, `RDX=0x000000760154E688`, `RSI=0x000000760154EF5D`, `RDI=0x000000760154E6E0`, `RSP=0x000000760154E660`, `RBP=0`, `R8=0x000001D6292C0000`, `R9=0x0000007601631000`, `R10=0x000001D629510000`, `R11=0x000000760154E3A0`, and `R12–R15=0`.
- Faulting thread: process/thread `6460.51BC` (WinDbg hexadecimal IDs), the test's main thread. Guest worker IDs had already reported returning to the host.
- Stack: MSVC list/hash cleanup → `DirectExecutionBackend::~DirectExecutionBackend` → `CpuDispatcher::~CpuDispatcher` → `LayraRuntime::Run` → `TestRuntimeInitializerExecutionOrder`.
- The test log showed all two pre-initializers, `DT_INIT`, two init-array entries, and process entry returning successfully before teardown.

This ruled out an access violation in the synthetic guest instruction stream. The native fault occurred while destroying the backend's import-stub container. The execution lifecycle was leaving the worker in a terminal state from inside the vectored exception handler: the backend replaced the suspended thread's start context with guest registers, then called `ExitThread` directly while the worker was running with a guest stack. Terminal guest events now restore the original suspended Windows start context and resume through `GuestThreadProc`, allowing normal thread return. This applies to the host-return sentinel, guest memory faults, failed HLE return-address reads, and other trapped guest exceptions.

The correction was checked against the original failing test, which passed immediately after the context restoration change, and against 100 repeated runtime create/run/destroy cycles. The available native dump identified where invalid state surfaced; it did not identify a single earlier write that poisoned the STL proxy. The controlled before/after behavior and lifecycle stress establish the thread handoff as the cause addressed here, while the precise internal write that damaged the proxy remains unobserved.

The already-built Phase 1 Release loader test passed. The fresh Phase 2.1 Debug binary reproduced the teardown failure before the correction, then passed after it. This confirms the regression is in the Phase 2 execution path, rather than the preserved Phase 1 loader assertions.

The final Debug loader test was also run under `cdb` with access violations configured to break; it completed without an access violation. MSVC AddressSanitizer was attempted earlier, but that run exited without an actionable sanitizer report, so the native debugger trace is the usable diagnostic evidence for this fixed-address execution backend.

## Ownership and teardown

- `LayraRuntime::Run` owns a stack-local `CpuDispatcher`; it is destroyed before `Run` returns.
- `CpuDispatcher` shares the guest memory and module registry and owns a shared native backend.
- `TryExecute` is synchronous. It waits for its worker to exit before removing the worker ID from the active VEH table and closing the thread handle. The borrowed `CpuContext` remains alive until that wait completes.
- The backend's VEH registration is removed when the backend is destroyed, after synchronous guest execution has ended.
- `SelfImage` retains loader metadata. Its mapped guest bytes are owned by `NativeVirtualMemory`; the final shared-memory owner releases the reserved granules in `NativeVirtualMemory::~NativeVirtualMemory` / `Clear`.
- Failed image loading and initializer traps are covered by cleanup tests. Runtime destruction after successful execution is checked with `VirtualQuery` to confirm the image address is free.

## ABI and exception limits

- Native guest execution uses the host x64 instruction set and a mapped guest stack. Stack-passed guest arguments are therefore present in guest memory, but HLE handlers currently have no typed stack-argument marshalling layer.
- Integer register arguments are available in `CpuContext`. XMM0–XMM15 and MXCSR are synchronized at the VEH boundary. Floating-point HLE argument/result conventions have not been validated against PS5 binaries.
- Variadic HLE calls and aggregate argument/return classification are unsupported.
- Guest callbacks into host code are unsupported beyond registered import stubs.
- YMM upper halves and extended processor state are not transferred by the direct backend; AVX guest code may observe incorrect vector state across HLE boundaries.
- Guest FS/GS base handling and per-thread guest TLS are incomplete and remain later work.
- HLE C++ exceptions are contained and reported. Guest access violations and other unhandled guest exceptions become explicit CPU or memory-fault results. The host GUI/runtime is not a general process-isolation boundary for arbitrary native guest code.
- The host nonvolatile GPR regression checks RBX, RBP, RSI, RDI, and R12–R15 across a guest dispatch callback. It does not validate XMM6–XMM15 preservation by arbitrary host callbacks.

## Regression coverage

`LayraPS5LifecycleTests` runs with a 180-second CTest timeout and covers normal guest return, 100 repeated guest executions through one dispatcher, host nonvolatile GPR preservation, malformed-load cleanup, initializer-trap cleanup, and 100 runtime creation/execution/destruction cycles. The Phase 2 synthetic HLE guest-import test remains separate and is part of the complete CTest suite.

The MASM register probe is test-only and uses LayraPS5 code exclusively. No SharpEmu implementation code was copied.
