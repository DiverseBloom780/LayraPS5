# Phase 2 HLE inventory

This inventory covers every candidate export mapping found in LayraPS5's existing HLE sources when Phase 2 began, plus the source units now included in CMake. A mapping present in source is not proof that the NID is correct. Only entries explicitly marked runtime registered are available to a guest in the default runtime.

Status meanings:

- **Functional**: behavior is implemented for the documented scope and has a focused test.
- **Partial**: some behavior exists, but important semantics, integration, or safety are incomplete.
- **Stubbed**: returns an explicit unsupported result or previously fabricated success/placeholder behavior.
- **Missing**: removed or withheld because the existing behavior exposed host resources or fabricated guest pointers and no safe replacement exists.
- **Withheld**: no retail NID is registered; the reference evidence is absent or belongs to a different generation. A test-only synthetic interface may exist separately and is never advertised as retail.

## Summary

| Measure | Count |
| --- | ---: |
| Source candidate mappings reviewed | 92 |
| Functional | 8 |
| Partial | 42 |
| Stubbed | 53 |
| Missing | 2 |
| Withheld | 8 |
| Runtime registered in `CreateDefault` | 84 |
| Test-only synthetic exports (not default) | 1 |
| CMake HLE implementation units compiled | 11 |

The summary counts below predate the Cycle 3 audio/pad additions and the three Cycle 4 exception-handler mappings; the device/exception sections are authoritative for those runtime-registered mappings. The current default registry registers 465 HLE exports after the Cycle 16 runtime additions (442 after Cycle 15 plus 23 AGC HLE exports added in Cycle 16). These are bookkeeping numbers, not an ABI total.

The classifications describe the candidate implementations, not the total public PS5 ABI. The project does not yet have a complete export database, so the number of exports still missing from LayraPS5 as a whole is unknown.

## Kernel and libc initialization

Candidate NIDs and function names below are from LayraPS5's sources. Identifiers were compared with the local SharpEmu reference; `verified` means the same NID and symbol name occur there. SharpEmu is used as an identifier and architecture cross-check, not copied as an implementation source.

| Library / symbol | NID | Status | Default runtime | Notes |
| --- | --- | --- | --- | --- |
| libKernel / `sceKernelGetCompiledSdkVersion` | `WB66evu8bsU` | Functional | Yes | Returns success as in the reference implementation. |
| libSceCoredump / `sceCoredumpRegisterCoredumpHandler` | `8zLSfEfW5AU` | Partial | Yes | Stores callback and context; callback invocation / coredump production is absent. |
| libc / `_init_env` | `bzQExy189ZI` | Partial | Yes | Verified initialization hook is currently a no-op. |
| libKernel / `exit` | `uMei1W9uyNo` | Stubbed | No | Guest entry termination is not wired into lifecycle control; no longer reports success. |
| libc / `catchReturnFromMain` | `XKRegsFpEpk` | Stubbed | No | Same missing guest-exit transition. |
| libc / `atexit` | `8G2LB+A3rzg` | Stubbed | No | Callback registration / execution is absent. |
| libKernel / `sceKernelGetCurrentCpu` | `Fz4vQ9V3X+0` | Stubbed | No | Identifier not found in the reference; previous fixed core-zero answer removed from registration. |
| libc / `getpid` | `nNq12z349cE` | Stubbed | No | Identifier not found in the reference; previous fixed PID answer removed from registration. |
| libSceSysmodule / `sceSysmoduleLoadModule` | `g8cM39EUZ6o` | Stubbed | No | Previous implementation always succeeded without loading a module. |
| LibcInternalExt / `sceLibcHeapGetTraceInfo` | `NWtTN10cJzE` | Missing | No | Removed: the implementation returned host `calloc` pointers as guest addresses. NID was not verified. |

The three kernel mappings retained in the default registry have reference-matched identities. The two partial mappings are not claimed as full kernel/service emulation.

## Startup initializer policy

Cycle 11 aligns the runtime with SharpEmu's observed startup order. Dependency `DT_INIT` and init arrays run in dependency order, and the main image `DT_PREINIT_ARRAY` runs before process entry. The main image `DT_INIT` and init array are **not** run by the runtime; the guest CRT `_start` calls them, and the main module is marked initialized only after entry returns successfully (`ORBIS_GEN2_OK`). Synthetic fixtures model a guest `_start` that calls the main initializer exactly once. This is a startup-order change, not an HLE export change; no retail NID was added for it.

## Kernel file operations

The eleven `sceKernel*` file NIDs and the POSIX `open`/`read`/`write`/`close`/`stat`/`fstat`/`_fstat`/`_open`/`_read`/`_write`/`_close`/`lseek` aliases are implemented and registered by `CreateDefault` against the runtime-owned `GuestFileSystem`. NIDs, success/errno convention and layout were taken from the local SharpEmu reference (`KernelRuntimeCompatExports` / `KernelMemoryCompatExports`): success returns 0 with the value in RAX, failure returns -1 and writes a 32-bit errno at `ctx.fsBase + 0x40`. `GuestFileSystem` resolves every guest path inside the most specific configured mount and rejects absolute host paths, drive letters, UNC prefixes, `..`, reparse points and paths canonicalizing outside the root; Windows handles are re-checked with `GetFinalPathNameByHandleW` after opening. Read-only mounts reject mutation before touching the host. `LayraRuntime::SetGuestMounts` installs the mount table, and completion closes every guest descriptor.

| Symbol | NID | Status | Default runtime | Notes |
| --- | --- | --- | --- | --- |
| `sceKernelOpen` | `1G3lF1Gg1k8` | Functional | Yes | O_RDONLY/O_WRONLY/O_RDWR, create/truncate/append and mode; read-only mount enforcement; checked final path. |
| `sceKernelClose` | `UK2Tl2DWUns` | Functional | Yes | Invalid handles return `EBADF`; descriptors are invalidated after close. |
| `sceKernelStat` | `eV9wAD2riIA` | Functional | Yes | Writes the verified 120-byte `GuestStat`; bad paths return `ENOENT`/`EFAULT`. |
| `sceKernelFstat` | `kBwCPsYX-m4` | Functional | Yes | Real size/times/mode from the open host handle. |
| `sceKernelRead` | `Cg4srZ6TKbU` | Functional | Yes | Bounded host read, checked guest destination, advances the descriptor. |
| `sceKernelLseek` | `oib76F-12fk` | Functional | Yes | SET/CUR/END with negative and overflow checks. |
| `lseek` | `Oy6IpwgtYOk` | Functional | Yes | POSIX alias of `sceKernelLseek`; same handler and errno rules. |
| `open` | `wuCroIGjt2g` | Functional | Yes | POSIX alias of `sceKernelOpen` (Cycle 15). |
| `read` | `AqBioC2vF3I` | Functional | Yes | POSIX alias of `sceKernelRead` (Cycle 15). |
| `write` | `FN4gaPmuFV8` | Functional | Yes | POSIX alias of `_write` (Cycle 15). |
| `close` | `bY-PO6JhzhQ` | Functional | Yes | POSIX alias of `sceKernelClose` (Cycle 15). |
| `stat` | `E6ao34wPw+U` | Functional | Yes | POSIX alias of `sceKernelStat`; libc identity, returns 0 or -1 with guest errno (Cycle 15). |
| `fstat` | `mqQMh1zPPT8` | Functional | Yes | POSIX alias of `sceKernelFstat`; libc identity (Cycle 15). |
| `_fstat` | `A0O5kF5x4LQ` | Functional | Yes | POSIX alias of `sceKernelFstat`; libKernel identity (Cycle 15). |
| `sceKernelWrite` | `4wSze92BhLI` | Functional | Yes | Read-only mounts fail before writing; bounded host write, checked guest source. |
| `sceKernelMkdir` | `1-LFLmRFxxM` | Functional | Yes | Creates one directory on a writable mount; existing path `EEXIST`, missing parent `ENOENT`, read-only mount `EACCES`; mode is ignored. |
| `sceKernelRmdir` | `naInUjYt3so` | Functional | Yes | Removes an empty directory; non-empty `ENOTEMPTY`, missing `ENOENT`, read-only mount `EACCES`; mount root is refused. |
| `sceKernelUnlink` | `AUXVxWeJU-A` | Functional | Yes | Removes one file; missing `ENOENT`, read-only mount `EACCES`. |
| `sceKernelRename` | `52NcYU9+lEo` | Functional | Yes | Moves one file or directory inside a writable mount; cross-mount `EXDEV`, missing source `ENOENT`, read-only mount `EACCES`. |

`ioctl`, `fcntl` and `access` are not registered. `LayraPS5KernelFsTests` covers the sandbox and host I/O, plus mkdir/rmdir/unlink/rename success and error cases; `LayraPS5GuestFsAbiTests` covers NID registration, guest ABI, errno and mounted descriptors directly, plus the four mutation exports; `LayraPS5GuestFsRuntimeTests` executes open → read → lseek → fstat → stat → close, a writable-mount open/write/close, and bad-open → errno through the production loader, recompiler and HLE registry.

## Guest exception handlers

Three SharpEmu-derived `libKernel` NIDs are registered for Gen4 and Gen5. The handler/ucontext ABI is deliberately
generic/synthetic: a handler is called on a dedicated guest exception stack with `(signum, 0, 0)`. The tested
signals are divide error, page fault, invalid opcode and explicit guest raise. Unhandled faults remain
`GuestException`; handlers are process-wide for the runtime session and are cleared at runtime teardown rather
than at thread exit, and removing an uninstalled handler returns `ORBIS_GEN2_ERROR_NOT_FOUND`. Cycle 5 retries at
the exact faulting RIP with the interrupted GPR/RFLAGS/SIMD/RSP/TLS context restored and records the fault address
and classification; a pre-fault store is not replayed. The ABI is still not a retail `SceKernelExceptionHandler`
layout claim; handler register changes are not applied to the interrupted context.

| Symbol | NID | Status | Default runtime | Notes |
| --- | --- | --- | --- | --- |
| `sceKernelInstallExceptionHandler` | `WkwEd3N7w0Y` | Functional (synthetic ABI) | Yes | Per-process handler table; validates the signal and a non-null guest handler. |
| `sceKernelRemoveExceptionHandler` | `Qhv5ARAoOEc` | Functional (synthetic ABI) | Yes | Removes one signal handler; missing handlers return the shared not-found result. |
| `sceKernelRaiseException` | `il03nluKfMk` | Functional (synthetic ABI) | Yes | Delivers to the calling thread or a target worker through the scheduler. |

`LayraPS5GuestExceptionTests` covers a divide handler that fixes the divisor and retries, a pre-fault side-effect
proof, a page-fault handler that patches the faulting load, an invalid-opcode handler that patches UD2, delivery to a
worker, retry-limit handling, handler removal and an unhandled fault. No retail exception ABI or game compatibility
is claimed.

## Synthetic test-only GPU submission boundary

No retail `libSceGnmDriver` export is registered by the default runtime or by `CreateDefaultForTesting`. The local reference snapshot documents Gen4 submission NIDs only; those are not PS5 ABI evidence, so Gen5 equivalents were not invented. The integrated E2E path instead uses one deliberately synthetic export:

| Library | Symbol | NID | Generation | Registration |
| --- | --- | --- | --- | --- |
| `libLayraTest` | `layraTestGnmSubmitCommandBuffers` | `LayraTestGnm` | Gen5 | `LayraRuntime::CreateDefaultForTesting` only |

The handler is reachable through normal loader relocations/HLE stubs. Guest arguments are `count` (RDI), a guest pointer to 64-bit command-buffer addresses (RSI), and a guest pointer to 32-bit sizes (RDX). It validates count 1-512, array address overflow/readability and each non-zero 4-byte-multiple buffer range, then calls the runtime-owned `GraphicsService`. It returns 0 only after a successful render and guest-memory writeback; host exceptions and all validation/render failures return -1. The synthetic identity is never described as a Sony interface and is absent from the default runtime.

`LayraPS5GraphicsE2ETests` loads a Gen5 ELF through the production loader, recompiles the guest entry with the production recompiler, resolves the synthetic submit plus verified VideoOut imports, submits guest AGC buffers and guest GFX10 shaders, renders a 64x64 RGBA8 target, registers that same guest buffer with VideoOut, flips it and verifies the immutable published frame. It also covers repeated launch/render/teardown cycles, guest HLE compute followed by a graphics submission consuming its output, two-buffer submission, two-flip sequencing, 32x32/64x64 target recreation across launches and inside one service run, HLE count-0/zero-size rejection, same-run failed-submission/flip prior-frame preservation, six malformed/unmapped diagnostics, pre-set cancellation and idempotent shutdown. The actual published frame is `build-audit/artifacts/guest_frame_e2e.png`; the run reported an NVIDIA GeForce RTX 5070 with `VK_LAYER_KHRONOS_validation` enabled. This is synthetic evidence, not retail GNM compatibility.

## AGC/GFX10 graphics foundation

These are not retail HLE exports, so they are outside the registry counts above. `src/core/gpu/` contains a production AGC type-3 packet decoder and command processor for NOP, SetContextRegister, SetShaderRegister, DrawIndexAuto, DrawIndex2/DrawIndexOffset2, index base/type/size, NumInstances, DispatchDirect, EventWriteEndOfPipe and IndirectBuffer; bounded indirect recursion and explicit truncation/unknown-opcode diagnostics. Indexed draws upload guest indices (8-bit indices expand to 16-bit) and submit `vkCmdDrawIndexed`; guest viewport/scissor are dynamic pipeline state with clipping coverage. A GFX10 decoder/IR and direct SPIR-V translator cover SOPP/EXP and the VOP1/VOP2/VOPC/VOP3 forms used by the acceptance fixtures, and a Vulkan context/offscreen target/pipeline cache performs the draw and copies pixels back through checked guest memory. `GraphicsService` snapshots submitted buffers, validates ranges/alignment/extents/formats/overflow, serializes submissions, bounds fence waits and owns target/pipeline lifetimes. `LayraPS5GpuGuestTriangleTests` accepts a 64x64 RGBA8 frame generated from guest command words and guest VS/PS words; `LayraPS5GraphicsE2ETests` proves the loader/recompiler/HLE/AGC/GFX10/Vulkan/VideoOut path. Cycle 4 adds BGRA8 textures/targets, `R32G32B32_FLOAT` attributes, separate front/back stencil with a half-screen region, blend constants/MIN/MAX, a descriptor/content-hash upload cache and named format rejection. Cycle 5 adds a fixed `uvec4[4096]` shader-visible UBO loaded with `S_LOAD_DWORDX4`, one compute storage-buffer V# at compute user-data SGPR 0 with `BUFFER_STORE_DWORD`, compute dispatch/local-size SPIR-V and readback, and up to eight MRT color attachments through `CB_COLORn` with per-attachment readback/clear/write masks. The compute fixture checks exact output and graphics consumption; the service also routes compute, copies back only shader-stored dwords, and builds two-target MRT targets with per-attachment masks. Multi-target blending is a named rejection. No GNM state, arbitrary descriptor/binding layouts, general compute ABI, direct presentation or retail-shader coverage is claimed; compute without the modeled storage descriptor remains a named rejection.

## libc standard I/O

The 15 candidate NIDs are unverified except `fopen` (`xeYO4u7uyJ0`), which was found in the local reference with the same name. No stdio mapping is runtime registered. Direct host `FILE*` operations and guest `FILE*` incompatibility make the current implementation unsafe to expose as a guest libc ABI.

| Symbol | NID | Status | Notes |
| --- | --- | --- | --- |
| `fopen` | `xeYO4u7uyJ0` | Partial | Opens arbitrary host paths; no guest VFS. |
| `fclose` | `2v91Xk24M1A` | Partial | Host FILE handle table; guest stream semantics unverified. |
| `fread` | `7K3w8291Lk0` | Partial | Multiplication / allocation bounds and guest write result need validation. |
| `fwrite` | `4G2v8391QpE` | Partial | Host file writes; guest ABI and error reporting unverified. |
| `fseek` | `9W9v6104Yk0` | Partial | Host `long` offset may not match guest `long` width. |
| `ftell` | `1P3h7201RmA` | Partial | Host return width / guest ABI unverified. |
| `fflush` | `3Q8v7204Lk0` | Partial | Host stream operation. |
| `fgetc` | `6X3v8291MnA` | Partial | Host stream operation. |
| `fputc` | `8K3h7201LkE` | Partial | Host stream operation. |
| `puts` | `2W8v9202XjA` | Partial | Logs guest text, but return value and stdout routing are incomplete. |
| `printf` | `5K8w8291Lk0` | Stubbed | Logs only the format string; no guest variadic argument decoding. |
| `snprintf` | `7G2v7391QpE` | Stubbed | Copies the format string without formatting arguments. |
| `_Getpctype` | `sUP1hBaouOw` | Implemented | Returns the guest-resident 257-entry int16 C-locale table (`table[0] = EOF`, `table[c+1] = c`), not a host pointer. |
| `_Getptolower` | `1uJgoVq3bQU` | Implemented | Returns the guest-resident lowercase table at `table + 1`; verified against shadPS4 and orbisLibGen metadata. |
| `_Getptoupper` | `rcQCUr0EaRU` | Implemented | Returns the guest-resident uppercase table at `table + 1`. The 257-entry `-1..255` model is retained; a 384-entry `-128..255` SharpEmu layout was not adopted because the guest pointer and observed accesses only prove the `-1..255` range. Indexes below `-1` are not claimed safe. |

**Cycle 7 additions:** `sprintf` (`tcVi5SivF7Q`) formats the SysV integer/pointer/char/string conversions into a checked guest buffer. **Cycle 8 adds `vsprintf_s` (`+qitMEbkSWk`)**: it reads the guest SysV `__va_list_tag`, formats the tested conversions into a size-bounded guest destination, and returns `-1` with `dest[0]=0` when the result would not fit. Direct-memory services now include `sceKernelReleaseDirectMemory` (`MBuItvba6z8`), `sceKernelCheckedReleaseDirectMemory` (`hwVSPCmp5tM`), `sceKernelMunmap` (`cQke9UuBQOk`) and `munmap` (`UqDGjXA5yUM`); releases remove tracked allocations and double-release returns an explicit invalid-argument error. Cycle 9 replaces the old 16 MiB window with the reference 16 GiB direct + 448 MiB flexible layout, 16 KiB pages, a free-range allocator and shared lazy backing. `sceKernelMapDirectMemory2` (`BQQniolj9tQ`) is no longer an alias: it decodes the distinct `(out, len, memoryType, prot, flags, physical, [rsp+8] alignment)` ABI. `sceKernelReserveVirtualRange` (`7oxv3PPCumo`) records sparse guest ranges without host commit and selects a free guest range for non-fixed requests. prot `0xC2` is accepted as write (GPU/cache bits 0x40/0x80 are ignored), direct views reject CPU-execute, and both `sceKernelAvailableDirectMemorySize` forms plus configured/available flexible sizes are registered. The C11/Dinkumware thread layer now includes `_Cnd_init/signal/broadcast/wait/destroy`, `_Mtx_unlock/destroy`, `_Thrd_id/current/yield/equal`, `strcspn`, `time`, `srand`, and process time counter/frequency. `_Cnd_wait` releases and reacquires the caller's guest mutex. `__cxa_thread_atexit` is registered but returns `ORBIS_GEN2_ERROR_NOT_IMPLEMENTED` because guest destructors at thread exit are not run; it does not report placeholder success. `sceKernelDlsym` resolves guest modules, HLE data and existing import stubs; unknown NIDs return `SCE_KERNEL_ERROR_ESRCH`. For libkernel handles `0x2001` and `0x1`, Cycle 17 derives the NID from the symbol name and returns a guest-callable dynamic HLE trampoline for a registered export that the image never imported; an unregistered name still returns `0x80020003` and leaves the output pointer unchanged. Other handles are not independently validated. `LayraPS5HleLibcInternalTests` cross-checks all 256 case-table bytes and the sprintf output.

**Cycle 10 direct-memory and C++ runtime additions:** `sceKernelVirtualQuery` (`rVjRvHJ0X6c`) writes the Gen5 72-byte descriptor (region start, direct offset/type, protection, state) from the live reservation/direct map and fails explicitly for an invalid address or destination. `sceKernelReleaseDirectMemory` (`MBuItvba6z8`) now removes only the direct allocation: existing virtual views stay readable until `sceKernelMunmap`, matching the SharpEmu "Mapped views are untouched" behavior; a later query no longer reports direct tracking once the physical allocation is gone. A fixed map without `NO_OVERWRITE` (`0x80`) replaces overlapping mappings; with `0x80` it returns ENOMEM over any range that is not free, including a reservation. The libc++ guard path is explicit: `__cxa_guard_acquire` writes pending `0x100` and returns 1 to the caller that must construct; a pending guard owned by another thread yields until release or abort instead of reporting completion, while same-thread re-entry returns 0; `__cxa_guard_release` writes complete `1`. Writing complete `1` during construction made guests skip constructors. HLE tests cover reserve/query, release with readable views, cleared tracking, fixed-map replacement/rejection and the guard protocol. **Cycle 12 batch-map additions:** `sceKernelBatchMap` (`2SKEx6bSq-4`) and `sceKernelBatchMap2` (`kBJzF8x4SyE`) decode the 32-byte batch entry array and perform real direct map (op 0), unmap (op 1), protect (op 2), flexible map (op 3) and type-protect (op 4) operations against the shared pool. `sceKernelBatchMap` supplies the fixed flag `0x10`; `sceKernelBatchMap2` takes flags from RCX. Both write the processed entry count to RDX and stop on the first failing entry; the focused test covers fixed direct/flexible maps, unmaps, `VirtualQuery` metadata, `NO_OVERWRITE` rejection and invalid zero-length entries.

**Dependencies:** host CRT, process-global stream and ctype tables, guest memory. Variadic formatting beyond the tested conversions, guest `FILE` layout, and VFS integration are not implemented. `vsprintf_s` is bounded by the declared destination and does not expose host pointers.

## Device and user service candidates

Every NID in this section except `libSceVideoOut` is unverified against the local reference. VideoOut is the exception: nine of its exports are implemented against a real buffer/presentation path, registered by the default runtime, and covered by focused and guest-machine-code tests. AudioOut/Pad services are runtime-owned and registered; their HLE tests use capture/synthetic sinks and no physical speaker or controller is claimed. The GUI installs an optional SDL3 playback stream, polls an SDL3 gamepad into `PadService`, and maps vibration to `SDL_RumbleGamepad`; the owner manual procedure in [COMPATIBILITY.md](COMPATIBILITY.md) is the device check. The remaining registration entry points log a warning and register nothing; the default runtime does not call them. Their original candidate implementations used fixed handles, synthetic success, fabricated device state, or unverified structures.

| Library | Symbol | NID | Status | Known limitation |
| --- | --- | --- | --- | --- |
| libScePad | `scePadInit` | `hv1luiJrqQM` | Functional | Initializes the runtime-owned service; no device claim. |
| libScePad | `scePadOpen` | `xk0AcarP3V4` | Functional | Validates type 0..2/index 0..7, returns an owned session handle. |
| libScePad | `scePadClose` | `6ncge5+l5Qs` | Functional | Idempotent session teardown by handle. |
| libScePad | `scePadReadState` | `YndgXqQVV7c` | Functional | Serializes the 0x78-byte ScePadData layout into checked guest memory. |
| libScePad | `scePadRead` | `q1cHNfGycLI` | Functional | Validates `count` 1..64, writes one 0x78-byte snapshot and returns 1 (SharpEmu contract). |
| libScePad | `scePadSetVibration` | `yFVnOdGxvZY` | Functional | Reads the two-byte `ScePadVibrationParam` pointer from Rsi, stores large/small motor bytes; observed through `GetVibration`. |
| libScePad | `scePadSetLightBar` | withheld | Withheld | No verified NID or host light-bar output. |
| libScePad | `scePadResetLightBar` | withheld | Withheld | No verified NID or host light-bar output. |
| libSceAudioOut | `sceAudioOutInit` | `JfEPXVxhFqA` | Functional | Initializes the runtime-owned service; no audio-device requirement. |
| libSceAudioOut | `sceAudioOutOpen` | `eKNvsT22rsY` | Functional | Six-argument form `(userId,type,index,length,freq,param)`; validates mono/stereo/8ch, 1..kMaximumFrames and 8..192 kHz. |
| libSceAudioOut | `sceAudioOutOutput` | `QOQtbeDqsT4` | Functional | Reads the port-sized guest frame block and converts S16 or F32 to S16 with exact rounding when param bit 0 is set. |
| libSceAudioOut | `sceAudioOutClose` | `s1--uE9mBFw` | Functional | Removes the port handle. |
| libSceAudioOut | `sceAudioOutGetPortState` | `GrQ9s4IrNaQ` | Functional | Writes channel count and sample rate as two u32 values (project-defined, not a retail layout claim). |
| libSceAudioOut | `sceAudioOutSetVolume` | withheld | Withheld | No verified NID or volume state. |
| libSceAudioOut | `sceAudioOutGetLastOutputTime` | withheld | Withheld | No guest service-time clock. |
| libSceAudioOut | `sceAudioOutGetPortInfo` | withheld | Withheld | No verified port-info structure. |
| libSceVideoOut | `sceVideoOutOpen` | `Up36PTk687E` | Partial | Validates user/bus/index, returns a real port handle. |
| libSceVideoOut | `sceVideoOutClose` | `uquVH4-Du78` | Partial | Idempotent teardown of the port. |
| libSceVideoOut | `sceVideoOutGetResolutionStatus` | `6kPnj51T62Y` | Partial | Writes the verified 0x30-byte class/HDR/refresh-code structure; always 1080p SDR, 59.94 Hz code. |
| libSceVideoOut | `sceVideoOutRegisterBuffers` | `w3BY+tAEiQY` | Partial | Registers up to sixteen slots into one of four groups, validates attributes and pitch, probes mapped rows, returns 0 on success; occupied slots report `SLOT_OCCUPIED`, an occupied set `INVALID_INDEX`; no tiling. |
| libSceVideoOut | `sceVideoOutRegisterBuffers2` | `rKBUtgRrtbk` | Partial | 64-bit attribute with 16-byte entries, option from attribute `+0x18` (only 0 and 8), stack option tolerated, explicit group selection, returns 0 on success; shares validation with `RegisterBuffers`. |
| libSceVideoOut | `sceVideoOutUnregisterBuffers` | `N5KDtkIjjJ4` | Partial | Releases any registered group (0-3); the set holding the on-screen buffer is refused with `RESOURCE_BUSY`, an empty or never-registered set reports `INVALID_VALUE`. |
| libSceVideoOut | `sceVideoOutSubmitFlip` | `U46NwOiJpys` | Partial | Copies the guest buffer (honouring pitch) and publishes it to the frontend; accepts buffer index -1 as a buffer-less flip, accepts any flip mode, rejects indices outside -1..15 with `INVALID_INDEX`; no vblank pacing. |
| libSceVideoOut | `sceVideoOutSetFlipRate` | `CBiu4mCE1DA` | Partial | Stores the rate; timing is not modeled. |
| libSceVideoOut | `sceVideoOutGetFlipStatus` | `SbU3dwp80lQ` | Partial | Writes the 0x80-byte Gen5 status with real flip count/arg/current buffer and a -1 initial flip argument; process-time counters stay zero. |
| libSceVideoOut | `sceVideoOutGetBufferAttribute` | `8K3h7201LkE` | Missing | Removed: fabricated result and an unverified NID. |

| libSceGnmDriver | `sceGnmSubmitCommandBuffers` | `8K3h9102XjA` | Withheld | Gen4 reference NID only; not registered as PS5. No retail path. |
| libSceGnmDriver | `sceGnmSubmitDone` | `2W8v6291Lk0` | Withheld | Gen4 reference NID only; no queue/fence registration. |
| libSceGnmDriver | `sceGnmFlushGarlic` | `5G2v7391QpE` | Withheld | No retail registration or GPU memory operation. |
| libSceGnmDriver | `sceGnmInsertWaitFlipDone` | `1W9v8104Yk0` | Withheld | No retail registration; no queue/fence operation. |
| libSceGnmDriver | `sceGnmRegisterOwner` | `4P3h9201RmA` | Withheld | No retail registration; no fabricated owner handle. |
| libSceGnmDriver | `sceGnmInsertPushMarker` | `6Q8v7204Lk0` | Withheld | No retail registration; no command-buffer marker. |
| libSceGnmDriver | `sceGnmInsertPopMarker` | `9X3v8291MnA` | Withheld | No retail registration; no command-buffer marker. |
| libSceGnmDriver | `sceGnmValidateCommandBuffers` | `3K8w7201LkE` | Withheld | No retail registration; synthetic E2E validation is internal only. |
| libSceUserService | `sceUserServiceInitialize` | `4K8w9102XjA` | Stubbed | No user service state. |
| libSceUserService | `sceUserServiceTerminate` | `8G2v6291Lk0` | Stubbed | No user service state. |
| libSceUserService | `sceUserServiceGetInitialUser` | `2W9v7391QpE` | Stubbed | Fabricated user ID. |
| libSceUserService | `sceUserServiceGetUserName` | `5P3h8201RmA` | Stubbed | Fabricated name and unchecked writes. |
| libSceUserService | `sceUserServiceGetLoginUserIdList` | `7Q8v9204Lk0` | Stubbed | Fabricated user ID list. |
| libSceSystemService | `sceSystemServiceGetInitialUser` | `3K8w9102XjA` | Stubbed | Fabricated user ID. |
| libSceSystemService | `sceSystemServiceHideSplashScreen` | `7G2v6291Lk0` | Stubbed | No UI service integration. |
| libSceSystemService | `sceSystemServiceGetPowerStatus` | `1W9v7391QpE` | Stubbed | Does not produce power status. |

VideoOut NIDs were cross-checked against the local SharpEmu reference registry; that snapshot is a design reference, not hardware documentation. The implementation is Layra's own. Nine exports are registered for Gen5 only, because the status structures are the Gen5 ones. VideoOut accepts CPU-written buffers and the synthetic AGC/Vulkan readback buffer used by `LayraPS5GraphicsE2ETests`; tiled, 10-bit and HDR formats are rejected explicitly, and direct GPU presentation/vblank pacing are not implemented. `WaitForFrame` adds condition-variable synchronization while `LatestFrame()` remains non-blocking. Buffer groups follow the measured four-group, sixteen-slot contract: success returns 0, occupied slots report `SLOT_OCCUPIED` (0x80290010), an occupied set reports `INVALID_INDEX`, and the on-screen set cannot be unregistered (`RESOURCE_BUSY`). `LayraPS5VideoOutTests` covers handler validation, group/busy semantics, `RegisterBuffers2`, buffer-less flips, BGRA/RGBA capture and the status structures; `LayraPS5VideoOutGuestTests` executes guest machine code that opens a port, registers a pitched framebuffer, submits a flip and reads back status.

**Dependencies:** pad needs the input subsystem; video needs guest buffer registration/presentation; audio needs a guest audio queue and backend; GNM needs command processor, GPU memory and synchronization; user/system services need configured guest profile state. None are implemented by these candidate files.

## Game service stubs

These 21 NID/name pairs were matched to the local SharpEmu reference. They remain registered so imports resolve to a deliberate unsupported result rather than a misleading not-found or success. No service behavior is implemented. `Ikfdt-rIqCE` was removed because the reference maps it to a differently named symbol and did not validate LayraPS5's alias.

| Library | Symbol | NID | Status | Runtime |
| --- | --- | --- | --- | --- |
| libSceNpTrophy2 | `sceNpTrophy2GetGameInfo` | `4IzqhhUQ3nk` | Stubbed | Yes |
| libSceLibcInternal | `sceCesUcsProfileInitSJis1997Cp932` | `ZiDCxUUGbec` | Stubbed | Yes |
| libSceLibcInternal | `sceCesMbcsUcsContextInit` | `538bRGc6Zo8` | Stubbed | Yes |
| libSceNpUniversalDataSystem | `sceNpUniversalDataSystemTerminate` | `47UAEuQl+iI` | Stubbed | Yes |
| libSceNpGameIntent | `sceNpGameIntentTerminate` | `0HBYxYAjmf0` | Stubbed | Yes |
| libSceWebBrowserDialog | `sceWebBrowserDialogInitialize` | `jqb7HntFQFc` | Stubbed | Yes |
| libSceWebBrowserDialog | `sceWebBrowserDialogTerminate` | `ocHtyBwHfys` | Stubbed | Yes |
| libSceGameLiveStreaming | `sceGameLiveStreamingInitialize` | `kvYEw2lBndk` | Stubbed | Yes |
| libSceSharePlay | `sceSharePlayInitialize` | `isruqthpYcw` | Stubbed | Yes |
| libSceShareUtility | `sceShareTerminate` | `0IL1keINExQ` | Stubbed | Yes |
| libSceShareUtility | `sceShareFeaturePermit` | `YBiIdcDPrxs` | Stubbed | Yes |
| libSceVoice | `sceVoiceInit` | `9TrhuGzberQ` | Stubbed | Yes |
| libSceVoice | `sceVoiceSetThreadsParams` | `clyKUyi3RYU` | Stubbed | Yes |
| libSceVoice | `sceVoiceCreatePort` | `nXpje5yNpaE` | Stubbed | Yes |
| libSceVoice | `sceVoiceDeletePort` | `b7kJI+nx2hg` | Stubbed | Yes |
| libSceVoice | `sceVoiceConnectIPortToOPort` | `oV9GAdJ23Gw` | Stubbed | Yes |
| libSceVoice | `sceVoiceDisconnectIPortFromOPort` | `ajVj3QG2um4` | Stubbed | Yes |
| libSceVoice | `sceVoiceEnd` | `Oo0S5PH7FIQ` | Stubbed | Yes |
| libSceContentSearch | `sceContentSearchInit` | `dPj4ZtRcIWk` | Stubbed | Yes |
| libSceContentDelete | `sceContentDeleteInitialize` | `zoxb0wEChEM` | Stubbed | Yes |
| libSceVideoRecording | `sceVideoRecordingSetInfo` | `Fc8qxlKINYQ` | Stubbed | Yes |

## Build and registration matrix

| Implementation unit | CMake compiled | Default runtime registration | Why not registered |
| --- | --- | --- | --- |
| `kernel_exports.cpp` | Yes | 46 exports | Base kernel exports plus verified pthread create/name-create/join/exit/self/equal/yield and host-backed mutex/condvar/semaphore/event-flag services. Synchronization objects are host handles at guest addresses, not the retail layout. |
| `kernel_file_exports.cpp` | Yes | 7 exports | Seven SharpEmu-sourced NIDs are registered against a runtime-owned, mount-confined `GuestFileSystem`; other file API candidates stay unregistered. |
| `libc_internal_exports.cpp` | Yes | No | Unsafe host pointer export removed; remaining candidate NID unverified. |
| `libc_stdio_exports.cpp` | Yes | No | Registration is withheld; host FILE handles / paths, raw host pointers, varargs and ABI issues. |
| `pad_exports.cpp` | Yes | No | Registration is withheld; fabricated controller state and unverified NIDs. |
| `video_out_exports.cpp` | Yes | 9 exports | Buffer path, status structures and NIDs are cross-checked and tested; tiling, HDR/10-bit and vblank behavior are deliberately unsupported. |
| `audio_out_exports.cpp` | Yes | No | Registration is withheld; no audio backend and unverified NIDs. |
| `gpu_exports.cpp` | Yes | No (one test-only synthetic export) | Retail registration is withheld because only Gen4 reference NIDs exist; `CreateDefaultForTesting` installs the explicitly synthetic `LayraTestGnm` seam. |
| `user_service_exports.cpp` | Yes | No | Registration is withheld; fabricated user data and unverified NIDs. |
| `system_service_exports.cpp` | Yes | No | Registration is withheld; fabricated results and unverified NIDs. |
| `game_service_stubs.cpp` | Yes | 21 exports | NID/name pairs verified; each returns `ORBIS_GEN2_ERROR_NOT_IMPLEMENTED`. |

## Guest ABI audit

The guest uses the x86-64 System V argument registers: integer/pointer arguments begin in `RDI`, `RSI`, `RDX`, `RCX`, `R8`, `R9`; scalar floating-point arguments begin in `XMM0` through `XMM7`. Windows x64 uses a different integer argument order and reserves `XMM6` through `XMM15` as nonvolatile. Direct execution does not make the two C++ ABIs interchangeable: HLE functions are called with a single host pointer to `CpuContext`, and read guest arguments from that context.

The Windows backend now copies all 16 XMM registers and MXCSR between the exception `CONTEXT` and `CpuContext`; it already transfers guest GPRs and flags. HLE dispatch clears the context's RAX-written marker before each call, preserves an explicit 64-bit guest RAX, and uses the legacy `int` result only if the handler left RAX untouched. Host exceptions are contained and converted to `ORBIS_GEN2_ERROR_NOT_IMPLEMENTED`; unresolved imports return `ORBIS_GEN2_ERROR_NOT_FOUND`. Generation is checked while building the import map.

| ABI area | Phase 2 result | Remaining limit |
| --- | --- | --- |
| Integer arguments | Guest GPRs are copied to/from `CpuContext`; verified by test. | SysV stack arguments have no generic typed accessor yet. |
| Floating arguments | XMM0–15, their YMM upper halves and MXCSR are copied across the HLE boundary; synthetic execution test covers XMM0. | AVX register arguments remain 128-bit at the HLE ABI boundary; full AVX vector argument passing is not verified. |
| Return values | Explicit RAX is preserved at full width; fallback `int` is sign extended; tested. | API-specific RDX/XMM0 return conventions and aggregate classification need export metadata. |
| Stack alignment | Guest instructions execute directly and keep their own stack; HLE uses the guest RSP only to pop the guest return address. | No generic bridge for HLE callbacks that call back into guest code. |
| Structures | Pointer arguments are guest virtual addresses and must be read/written through `IVirtualMemory`. | By-value aggregate ABI classification and guest structure definitions remain per-export work. |
| Variadic calls | `vsprintf_s` decodes a guest SysV `__va_list_tag` (gp/fp offsets, overflow area, register-save area) into a checked destination; `sprintf` uses the SysV register/stack argument frame. `printf`/`snprintf` remain withheld. | va_list is read but not written back; `%n`, positional arguments, wide `%ls` and aggregate by-value arguments are not implemented. |
| Callbacks | Guest callback addresses can be stored as integers only. | Invocation, thread affinity, lifetime, and exception unwinding are not bridged. |
| Guest pointers | Context helpers route memory access through virtual memory; invalid memory results can be diagnosed. | Some compiled but unregistered legacy implementations still need rewrite before use. |

The synthetic Windows test executes guest machine code that places an integer in `RDI` and a double bit pattern in `XMM0`, calls a registered import trap, and verifies a 64-bit result returns through guest code to the host. It validates the implemented direct-execution path, not full PS5 software compatibility.

## Retail loader evidence (not HLE coverage)

Five owner-supplied decrypted eboots now pass the loader and dependency initializers (see
[COMPATIBILITY.md](COMPATIBILITY.md)). Their first common failure is a guest `UD2` in `libSceNpCppWebApi.prx`,
`libSceNpEntitlementAccess.sprx`, or the title's own `DT_INIT`. Imports to `libSceNpWebApi2`, `libSceHttp`,
`libSceJson2` and `libSceRtc` are currently unresolved because those libraries have no HLE exports and no guest
module file in the dump; the guest treats the failure as fatal. FMOD is supplied as guest modules
(`libfmod.prx`, `libfmodstudio.prx`), and duplicate FMOD exports resolve to the first definition in load order. This
section records loader evidence only; it does not register or claim any new retail NID.

## Phase 3 interfaces and limits

`ExportedFunction` preserves NID, symbol name, library name, supported generation, and a context-based handler. `ModuleManager` now validates registrations, retains the first registration deterministically, reports duplicate NIDs and ambiguous names, exposes sorted export snapshots, and rejects generation-incompatible lookup.

The current SELF import table and relocation path identify imports by NID only. They do not provide a library/module identity to dispatch, so the registry cannot yet resolve same-NID exports based on `DT_NEEDED` or PRX dependency order. Phase 3 should add an import key containing at least `(module identity, library identity, NID, generation)`, parse dependency metadata, and define strong/weak and re-export rules. Keep the existing NID-only lookup as an explicit fallback only for proven unambiguous exports.

The registry does not own loaded modules, dependency references, TLS images, callback lifetimes, or guest memory. Phase 3 will need module lifetime handles and unload rules before registering exports that retain guest callbacks. TLS module IDs and per-thread TLS blocks must be assigned as part of dependency loading before initializers or guest threads run. Do not make a callback or module unloadable while a registered handler can still reference its guest code.

## Cycle 12 additions (PPSA05366 runtime imports)

The Cycle 11 PPSA05366 trace (`build-audit/diagnostics/cycle11/PPSA05366-final.jsonl`) recorded only five runtime-hit
unresolved imports before the fault at `0x8016f8dd7`: `pztV4AF18iI` (511 hits), `DGMG3JshrZU` (2), `FM5NPnLqBc8` (2),
`9BcDykPmo1I` and `jMB7EFyu30Y`. These are now registered in `src/libs/kernel/runtime_compat_exports.h`:

| NID | Export | Library | Behaviour | Cross-check |
|---|---|---|---|---|
| `pztV4AF18iI` | `sincosf` | libSceLibcInternal | XMM0 low 32 bits as `float x`; writes checked `float` results to non-null RDI (sinp) and RSI (cosp) | KytyPS5 `src/libs/libC.cpp` (`LibcInternal::sincosf`) |
| `jMB7EFyu30Y` | `sincos` | libSceLibcInternal | Same with the low 64 bits of XMM0 as `double` | KytyPS5 `src/libs/libC.cpp` (`LibcInternal::sincos`) |
| `FM5NPnLqBc8` | `wcscpy` | libc | Copies 16-bit units with the terminator through checked memory; a null source writes a lone terminator | SharpEmu `KernelMemoryCompatExports.WcscpyFm5` |
| `9BcDykPmo1I` | `__error` | libKernel | Returns `fsBase + 0x40`, the TLS errno slot used by Layra's file HLE | SharpEmu `KernelRuntimeCompatExports.ErrorAddress` |
| `DGMG3JshrZU` | `sceKernelSetVirtualRangeName` | libKernel | Validates a name of 0..31 bytes and a mapped target range, then accepts; names are not stored | KytyPS5 `KernelSetVirtualRangeName`, SharpEmu `KernelSetVirtualRangeName` |

`LayraPS5HleTests` group `libc-internal` now runs `TestKernelCompatAdditions`, which checks all five handlers
through `InvokeHleHandler`. The headers and test file pass a Linux `g++ -std=c++20 -fsyntax-only` check; they have
not yet been built or run on the Windows host, and this is not retail compatibility evidence.

## Cycle 13 additions (PPSA03130 runtime imports)

The Cycle 12 PPSA03130 log (`LayraPS5.log`, 70.8M guest instructions) stopped in the CryEngine init because
`sceSysmoduleLoadModule(0x8c)` (`libScePngDec`) returned `NOT_FOUND`. Its fatal handler then entered libc `_Exit`,
which hit unresolved libKernel imports before a `UD2`. The following handlers are now registered:

| NID | Export | Library | Behaviour | Cross-check |
|---|---|---|---|---|
| `zE-wXIZjLoM` | `sceKernelDebugRaiseExceptionOnReleaseMode` | libKernel | Same fatal entry-exit path as `sceKernelDebugRaiseException`: nonzero RSI returns INVALID_ARGUMENT, else logs the error and stops the entry | SharpEmu |
| `6Z83sYWFlA8` | `_exit` | libKernel | Ends the guest entry with the low 32-bit RDI status instead of returning into the caller's `UD2` | SharpEmu |
| `pDuPEf3m4fI` | `sem_init` | libKernel | Address-keyed POSIX semaphore; count in RDX, maximum INT32_MAX; returns 0 or -1 with EINVAL | SharpEmu |
| `YCV5dGGBcCo` | `sem_wait` | libKernel | Blocks until a token is available; cancellation returns -1 with EINTR | SharpEmu |
| `IKP8typ0QUk` | `sem_post` | libKernel | Adds one token up to the maximum and wakes one waiter | SharpEmu |
| `cDW233RAwWo` | `sem_destroy` | libKernel | Removes the semaphore; unknown address returns -1 with EINVAL | SharpEmu |
| `1j3S3n-tTW4` | `sceKernelGetTscFrequency` | libKernel | Calibrated host TSC frequency (5 ms steady-clock sample), matching the recompiler's `RDTSC` | SharpEmu |
| `GBUY7ywdULE` | `scePthreadRename` | libKernel | Accepts the rename and returns 0; names are not stored | SharpEmu |
| `T72hz6ffq08` | `scePthreadYield` | libKernel | Alias of `PthreadYield` (`sched_yield`/`pthread_yield`) | KytyPS5, SharpEmu |
| `4J2sUJmuHZQ` | `sceKernelGetProcessTime` | libKernel | Microseconds from the steady-clock process time counter (counter divided by 1000) | SharpEmu |
| `QBi7HCK03hw` | `sceKernelClockGettime` | libKernel | Alias of `ClockGettime` (`clock_gettime`) | SharpEmu |

`sceSysmoduleLoadModule` now accepts ID `0x8c` (`libScePngDec`) as a known sysmodule. `LayraPS5HleTests` group
`exports` runs `TestKernelRuntimeCompatExports` for these handlers; group `logging` runs
`TestLogRepeatSuppression`. Consecutive identical log messages are collapsed into one line plus a
`Previous log message repeated N more time(s)` summary line so import spam cannot fill `LayraPS5.log`.

## Cycle 14 additions (PPSA03130 hang and recompiler gaps)

The next `LayraPS5.log` showed that PPSA03130 (Sniper Ghost Warrior Contracts 2) hung instead of exiting: guest
thread 11 made 12,116 calls to unresolved `pthread_cond_timedwait` (`27bAgiJmOh0`). The stub returned 0 at once,
so the wait loop never blocked and never yielded. The thread then hit unresolved `scePthreadKeyCreate`
(`geDaqgH9lTg`) and `scePthreadGetspecific` (`eoht7mQOCmo`) and stopped on a guest memory fault at
`0xffffffff8002001a`; the game stayed frozen until it was closed. The same log showed three other games stopping on
unimplemented recompiler instructions: `rorx` (PPSA07426), `vcvtps2pd` (PPSA03390) and 256-bit
`vpmovsxbw ymm, xmm/m128` (PPSA23226).

The following handlers are now registered in `src/libs/kernel/kernel_exports.cpp` and
`src/libs/kernel/runtime_compat_exports.h` (cross-checked against AnyPS5 `core/libs/prx/libkernel`):

| NID | Export | Library | Behaviour |
|---|---|---|---|
| `BmMjYxmew1w` | `scePthreadCondTimedwait` | libKernel | Relative timeout in microseconds; releases the mutex, waits in slices so cancellation stays responsive, reacquires the mutex; returns 0 or `ORBIS_GEN2_ERROR_TIMED_OUT` (`0x8002003c`) |
| `27bAgiJmOh0` | `pthread_cond_timedwait` | libKernel | Absolute `CLOCK_REALTIME` timespec; same wait core; returns 0, `ETIMEDOUT` (60) or `EINTR` (4) on cancellation |
| `EI-5-jlq2dE` | `scePthreadGetthreadid` | libKernel | Returns the calling guest thread id |
| `3eqs37G74-s` | `pthread_getthreadid_np` | libKernel | Same as `scePthreadGetthreadid` |
| `a2P9wYGeZvc` | `pthread_setprio` | libKernel | Records the priority per thread handle; handle 0 returns `EINVAL` (22); the scheduler does not use priorities yet |
| `geDaqgH9lTg` | `scePthreadKeyCreate` | libKernel | Allocates a 0-based key (max 512, first key 0) and stores the destructor address; returns SCE errors |
| `mqULNdimTn0` | `pthread_key_create` | libKernel | Same core; returns POSIX errno values |
| `PrdHuuDekhY` | `scePthreadKeyDelete` | libKernel | Frees the key and erases values stored under it; returns SCE errors |
| `6BpEZuDT7YI` | `pthread_key_delete` | libKernel | Same core; returns POSIX errno values |
| `eoht7mQOCmo` | `scePthreadGetspecific` | libKernel | Returns the value for the current guest thread and key, or 0 |
| `0-KXaS70xy4` | `pthread_getspecific` | libKernel | Same as `scePthreadGetspecific` |
| `+BzXYkqYeLE` | `scePthreadSetspecific` | libKernel | Stores a value for the current guest thread and key; returns SCE errors |
| `WrOLvHU0yQM` | `pthread_setspecific` | libKernel | Same core; returns POSIX errno values |
| `FXPWHNk8Of0` | `scePthreadAttrGetschedparam` | libKernel | Writes the attribute's stored priority as a 32-bit value (default 700) |
| `qlk9pSLsUmM` | `pthread_attr_getschedparam` | libKernel | Same core |
| `wtkt-teR1so` | `pthread_attr_init` | libKernel | Alias of `PthreadAttrInit` |
| `zHchY8ft5pk` | `pthread_attr_destroy` | libKernel | Alias of `PthreadAttrDestroy` |
| `E+tyo3lp5Lw` | `pthread_attr_setdetachstate` | libKernel | Alias of `PthreadAttrSetValue` |
| `2Q0z6rnBrTE` | `pthread_attr_setstacksize` | libKernel | Alias of `PthreadAttrSetValue` |
| `euKRgm0Vn2M` | `pthread_attr_setschedparam` | libKernel | Stores the priority from the parameter block into the attribute word |

Key values are tracked per guest thread and per key generation, so deleting and recreating a key does not expose
an old value. Key destructor addresses are stored but not called, because the worker teardown has no guest
re-entry hook yet. Attributes remain the existing opaque single-word model; the scheduler ignores attributes.

The recompiler now translates `RORX` (BMI2, 32/64-bit register or memory source, flags unchanged), legacy
`CVTPS2PD` and VEX `VCVTPS2PD` in the 128-bit and 256-bit forms, and accepts a YMM destination for
`VPMOVSX`/`VPMOVZX` (`vpmovsxbw ymm0, xmmword ptr [...]`). `LayraPS5RecompilerTests` has new `rorx` and
`cvtps2pd` cases, and the `avx2` case now covers 256-bit `VPMOVSXBW`. `LayraPS5HleTests` runs
`TestPthreadKeysAndTimedwait` in group `exports` and `pthread-keys`; it covers key create/get/set/delete and
slot reuse, thread id and priority exports, attribute priority get/set, expired and short deadlines, and a
signal that wakes a waiting thread. These are synthetic tests; no game was run on this machine.

## Cycle 15 additions (PPSA29344 initializer, POSIX file and kernel exports)

PPSA29344 (Beast of Reincarnation) is a PS4-to-PS5 backport dump. The owner ran `LayraPS5.exe --diagnose`; the log
stops during dependency initialization with guest RIP `0x80ca926ac` (`mov dword ptr [rax+0xB7250], 0x98`,
RAX=0). Mapping the SELF segments correctly shows that Layra loads the dump's `fakelib/libSceAgcDriver.sprx` and
`fakelib/libSceAgc.sprx` as guest modules. `libSceAgcDriver` DT_INIT opens `/dev/gc`; Layra has no GPU kernel
device, so init fails and the global AgcDriver context (`[0x22c10]`) stays NULL. `libSceAgc` DT_INIT then calls
`sceAgcDriverPassInfoDownward` (`aCfbPzyjU90`), which writes through the NULL context and faults.

The SharpEmu nightly log (`reference logs for LayraPS5/PPSA29344-20261227-141426.log`) shows that SharpEmu
does not load `fakelib` at all: it searches only `sce_module` and `app0`, loads `libc.prx` and the `Ak*.prx`
audio modules from the dump, and HLEs the GPU stack (AGC/GNM) in its own runtime. Layra has no `libSceAgc`,
`libSceAgcDriver`, `libSceRtc` or `libSceAmpr` HLE yet, so PPSA29344 still stops at the same fault. This is
the main blocker for that title and is not solved by the exports below.

The same log had four unresolved import hits, now registered:

| NID | Export | Library | Behaviour |
| --- | --- | --- | --- |
| `wuCroIGjt2g` | `open` | libKernel | POSIX alias of `sceKernelOpen`; shares the existing handler and errno rules |
| `bY-PO6JhzhQ` | `close` | libKernel | POSIX alias of `sceKernelClose` |
| `AqBioC2vF3I` | `read` | libKernel | POSIX alias of `sceKernelRead` |
| `FN4gaPmuFV8` | `write` | libKernel | POSIX alias of `_write`, including console descriptors |
| `E6ao34wPw+U` | `stat` | libc | POSIX alias of `sceKernelStat`; returns 0 or -1 with guest errno |
| `mqQMh1zPPT8` | `fstat` | libc | POSIX alias of `sceKernelFstat` |
| `A0O5kF5x4LQ` | `_fstat` | libKernel | POSIX alias of `sceKernelFstat` |
| `D4yla3vx4tY` | `sceKernelError` | libKernel | Zero stays zero; other values add `0x80020000` (32-bit wrap), as in AnyPS5 `libkernel/System/src/Error.cpp` and its tests |
| `0vTn5IDMU9A` | `sceKernelGetMainSocId` | libKernel | Returns `0x840f80` (base PS5 value measured on firmware 13.60 in AnyPS5 debt notes); the PS5 Pro value `0x840fd0` is not modeled |
| `39iV5E1HoCk` | `sceSysmoduleLoadModuleInternal` | libSceSysmodule | Index 0 returns `0x805A1000`; `0x8000001f` (libSceRegMgr) and known public IDs return 0; other IDs return `ORBIS_GEN2_ERROR_NOT_FOUND` |

`TestKernelFileExports` covers the POSIX aliases (open, read, stat, fstat, _fstat, close, and error paths),
`TestKernelRuntimeCompatExports` covers `sceKernelError` and `sceKernelGetMainSocId`, and
`TestInitClusterHandlers` covers `sceSysmoduleLoadModuleInternal`. `LayraPS5HleTests` groups `exports` and
`registry`, `LayraPS5GuestFsAbiTests` and `LayraPS5KernelFsTests` pass in Release. These are synthetic tests; no
game was run on this machine.

## Cycle 16 additions (AGC fakelib policy and minimal AGC HLE)

Loader policy (`LayraRuntime::LoadImage`):
- Guest modules from `fakelib/` whose module stem contains `agc` or `gnm` (case-insensitive) are not loaded: `libSceAgc`, `libSceAgcDriver`, `libSceGnmDriver` and any other Agc/Gnm-named fakelib module. Each skip logs `Skipping fakelib GPU module '<name>' ('<path>') required by '<module>'` and emits a loader diagnostic.
- `libSceAgc` and `libSceAgcDriver` are also registered HLE library names, so guest copies are HLE-provided and skipped wherever they are found.
- `libc.prx` and `Ak*.prx` keep their existing load path. Other fakelib modules keep loading; each loaded fakelib module logs `Loaded fakelib module '<name>' from '<path>'`.

PPSA29344 eboot import census: 71 unique NIDs from `libSceAgc` and 6 unique NIDs from `libSceAgcDriver`; every count is 1. The new `src/libs/agc/agc_exports.{h,cpp}` unit registers 23 of them for Gen5 (23 of 23 accepted; default registry total 465):

| NID | Export | Library | Behaviour |
| --- | --- | --- | --- |
| `23LRUSvYu1M` | `sceAgcInit` | libSceAgc | Versions 7..13 write `{version, 0}` to the state pointer and return 0; bad pointer or version returns `INVALID_ARGUMENT` or `MEMORY_FAULT` |
| `2JtWUUiYBXs` | `sceAgcGetRegisterDefaults2` | libSceAgc | Versions 7..13 return a lazily mapped guest pointer to a zeroed placeholder chunk at `0x6FFE00000000`; other versions return 0 |
| `wRbq6ZjNop4` | `sceAgcGetRegisterDefaults2Internal` | libSceAgc | Same query; separate zeroed placeholder chunk |
| `BfBDZGbti7A` | `sceAgcGetIsTrinityMode` | libSceAgc | Writes byte 0 (base PS5) to the output pointer; null or unwritable returns `MEMORY_FAULT` |
| `f3dg2CSgRKY` | `sceAgcCreateShader` | libSceAgc | Null header or code returns `INVALID_ARGUMENT`; otherwise writes the header pointer to `*dst` (when non-null) as a fake shader handle and returns 0. No header relocation or shader register patching (partial) |
| `dolOmWH+huQ` | `sceAgcGetFusedShaderSize` | libSceAgc | Validates dst/front/back and the GS(4)/GS(6) or HS(5)/HS(7) half pair; writes `registerCount*8` at +0 and alignment 4 at +8 |
| `D9sr1xGUriE` | `sceAgcCreatePrimState` | libSceAgc | Simplified create: returns 0 for a geometry shader and for empty cx/uc; null geometry shader returns `INVALID_ARGUMENT`. CX/UC register tables are not generated (partial) |
| `dbOlWdppb4o` | `sceAgcCreateInterpolantMapping2` | libSceAgc | Writes the 32-entry identity table (`0x191+i`, `i`); per-slot pixel-shader remapping is deferred (partial) |
| `X-Nm5KLREeg` | `sceAgcDriverRegisterOwner` | libSceAgcDriver | Null output returns `INVALID_ARGUMENT`; otherwise writes a fake owner handle (first is 2) |
| `W5z4eZrjEas` | `sceAgcDriverRegisterResource` | libSceAgcDriver | Writes a fake resource handle (first is 1) when the output is non-null; returns 0 |
| `UglJIZjGssM` | `sceAgcDriverSubmitDcb` | libSceAgcDriver | Counted no-op returning 0; first call logs packet address, dwords and flags |
| `AhGvpITrf4M` | `sceAgcDriverAgrSubmitDcb` | libSceAgcDriver | Counted no-op returning 0; first call logs packet fields |
| `gSRnr79F8tQ` | `sceAgcDriverSubmitAcb` | libSceAgcDriver | Counted no-op returning 0; first call logs queue and packet fields |
| `Yw0jKSqop+E` | `sceAgcDcbDrawIndexAuto` | libSceAgc | Counted draw no-op returning 0; first call logged |
| `B+aG9DUnTKA` | `sceAgcDcbDrawIndexOffset` | libSceAgc | Counted draw no-op returning 0; first call logged |
| `1q1titRBL6o` | `sceAgcDcbDrawIndirect` | libSceAgc | Counted draw no-op returning 0; first call logged |
| `t1vNu082-jM` | `sceAgcDcbDrawIndexIndirect` | libSceAgc | Counted draw no-op returning 0; first call logged |
| `k3GhuSNmBLU` | `sceAgcCbDispatch` | libSceAgc | Counted dispatch no-op returning 0; first call logged |
| `CtB+A9-VxO0` | `sceAgcDcbDispatchIndirect` | libSceAgc | Counted dispatch no-op returning 0; first call logged |
| `j3EtxFkSIhQ` | `sceAgcAcbDispatchIndirect` | libSceAgc | Counted dispatch no-op returning 0; first call logged |
| `YUeqkyT7mEQ` | `sceAgcDcbSetFlip` | libSceAgc | Counted flip no-op returning 0; first call logged. This shape has no label pointer; no VideoOut flip is submitted |
| `h9z6+0hEydk` | `sceAgcSuspendPoint` | libSceAgc | Counted frame-boundary no-op returning 0; first call logged |
| `wr23dPKyWc0` | `sceAgcCbReleaseMem` | libSceAgc | Counted fence no-op returning 0. When R9 (`Label*`) is non-null and stack `data_sel` is 1/5 (32-bit) or 2/3 (64-bit), the stack `data` value is written to the label immediately |

All 23 log their arguments on first hit (`[AGC]`). The remaining 54 imports stay unregistered (deferred): `sceAgcDriverAddEqEvent` (`w2rJhmD+dsE`, needs kernel event-queue integration), `sceAgcFuseShaderHalves` (`fd5Bp5tGTgo`), `sceAgcGetDataPacketPayloadAddress` (`V++UgBtQhn0`), `sceAgcDebugRaiseException` (`T6xuVw0KUJo`), three unknown NIDs (`-KRzWekV120`, `7Wa3aeJgeVU`, `qj7QZpgr9Uw`), all register/state/predication/marker/branch/nop/jump packet builders and their `GetSize` calls, event write, wait, acquire, release-patch, write-data and DMA calls, and the deferred details of `sceAgcCreatePrimState` and `sceAgcCreateInterpolantMapping2`. A call to a deferred import stops at the unresolved-import trap; no return value is guessed.

Tests: `TestAgcExports` (group `exports`) covers registration, init, owner/resource handles, shader handle, trinity query, register-defaults pointers, fused shader size, interpolant table, prim-state validation, submit/draw/dispatch/flip/suspend counters and immediate label completion. `TestFakelibGpuModulePolicy` (`LayraPS5LoaderTests --fakelib-policy`, CTest `LayraPS5FakelibPolicyTests`) loads a synthetic eboot that depends on fakelib `libSceAgc.sprx`, `libSceAgcDriver.prx`, `libSceGnmDriver.prx`, `libSceAgcHelper.sprx`, `libSceRtc.prx` and `AkAudio.prx`; the GPU modules are absent from `GuestModules`, and `libSceRtc.prx` and `AkAudio.prx` load and initialize. Release build, `LayraPS5HleTests exports`, `--fakelib-policy` and `--guest-libc` pass. No retail software was run on this machine.

## Cycle 17 additions (VEX gaps, kernel module/mprotect/debug exports, dlsym trampolines)

VEX/SSE decoder and recompiler gaps closed (128-bit and 256-bit forms; tests in `Recompiler_vex_gaps`):

- `vpmovmskb` (`66 0F D7`, legacy XMM and VEX YMM source, r32 destination): builds the byte sign mask, zero-extends the 32-bit destination and zeroes the upper YMM on VEX forms. Tests cover both source widths and zero-extension.
- `vcvtpd2ps` (`66 0F 5A`, legacy `cvtpd2ps` and VEX): legacy and VEX.128 convert `xmm/m128`. VEX.256 (`vcvtpd2ps xmm0, ymm1/m256`) keeps an XMM destination: four doubles convert to four floats in the low 128 bits and bits 128..255 of the destination YMM are cleared; legacy SSE preserves the upper YMM. Tests cover 1.0, negative zero, NaN and 4.0, register and memory sources.
- `vpminud` (`66 0F 38 3B`, legacy and VEX.128/VEX.256, register and memory source): unsigned dword minimum. Tests include `0xFFFFFFFF` versus 0 and `0x80000000` versus positive values.

Kernel exports registered in `src/libs/kernel/runtime_compat_exports.h` (default registry total 469):

| NID | Export | Behaviour |
| --- | --- | --- |
| `kUpgrXIrz7Q` | `sceKernelGetModuleInfo` | Handle lookup over loaded modules. Fills the 0x160-byte info struct: `size` u64 at +0, `name[256]` at +8, first segment `{base u64, size u32, protection i32 = 5}` at +0x108, `segmentCount` u32 at +0x148. Caller size 0 or 0x160 is accepted; other sizes return `EINVAL` without writing. Unknown handle returns `ESRCH`; null/unmapped info returns `EINVAL`/`EFAULT` |
| `IuxnUuXk6Bg` | `sceKernelGetModuleList` | Writes the total module count (u64) and ascending handles (int32). More modules than capacity writes the count and the capacity handles, then returns `EINVAL`. Null handles with zero capacity is a valid count-only query; null or unmapped count returns `EINVAL`/`EFAULT` |
| `vSMAm3cxYTY` | `sceKernelMprotect` | Updates tracked region protection and host page protection for the range through the shared `DirectV2::ProtectMappedRange` path, returns 0. The first call logs address, length and protection. Null address, zero length or invalid protection returns `EINVAL`; an unmapped range returns `0x80020002` |
| `9JYNqN6jAKI` | `sceKernelDebugOutText` | Reads the guest UTF-8 string (bounded 4096 bytes), strips trailing CR/LF, logs channel and text, returns 0. Null or unreadable string returns `EINVAL` |

`TestKernelModuleInfoListMprotectDebug` (HLE group `kernel-module`, also run by `exports`) covers each handler, including host protection changes and negative paths.

dlsym name lookup: handle 8193 is `0x2001`, the PS5SDK `__DLSYM_MODULE_ID_LIBKERNEL` pseudo-handle. All 116 dlsym miss lines in the log use this handle; the PPSA29344 launch contributes 65 unique names. Of those, 51 NIDs have existing guest import stubs (including `sceKernelMprotect` and `sceKernelDebugOutText`, which now also have registered handlers), 10 were registered HLE exports before this batch, and 4 are unregistered exports. `src/hle/ps_nid.h` computes the PS NID (SHA-1 with the Sony salt, first 8 bytes little-endian to big-endian, Base64 without padding, `/` to `-`). `src/hle/dynamic_hle_stubs.h` tracks trampoline slots at `0x720000000000` (16-byte stride, at most 4096). `LayraRuntime::ResolveDynamicSymbol` derives the NID for libkernel handles `0x2001`/`0x1`, looks up the registered HLE export and reuses an existing import stub when present; otherwise it maps a real RWX page, writes `UD2; RET` and returns that guest-callable address. The recompiler and direct-execution backends intercept the dynamic stub address and invoke the handler. Misses return `0x80020003` and never return a fake pointer. The four unregistered names (`sceKernelJitMapSharedMemory`, `sceKernelWriteRemapIntoPrtCommand`, `sceKernelAddAmprSystemEvent`, `sceKernelDeleteAmprSystemEvent`) stay unresolved. `LayraPS5HleTests dlsym` and `LayraPS5LoaderTests --dlsym` cover NID vectors, registry behavior and a guest image that calls dlsym by name and then calls the returned stub.

PPSA16527: the log segment for the libc.prx `DT_INIT` fault at `0x801ba9def` (RIP `0x801ba9de0`) has no `[HLE]` dispatch trace, and the BatchMap NIDs (`2SKEx6bSq-4`, `kBJzF8x4SyE`) do not appear in it. Whether BatchMap ran and which call produced `rdx=0` cannot be decided from this log; rerun with HLE call tracing is needed.

## shadPS4 alignment batch (pthread_once, condattr, sysmodule unload, LoadStartModule)

Small correction batch driven by the local shadPS4 study (`reference code for LayraPS5/shadPS4`, commit `cc8e058`). PS4-heritage APIs follow shadPS4 where shadPS4 and KytyPS5 agree; PS5-only APIs remain SharpEmu/KytyPS5 based.

- `scePthreadOnce` / `pthread_once`: control states changed to the shadPS4/KytyPS5 values 0 = NeverDone, 1 = Done, 2 = InProgress, 3 = Wait. The 16-byte control block has the state at +0 and a mutex pointer at +8; the handler touches only the state word. A second call on a Done block returns 0 without running init. A concurrent caller publishes Wait (3) and waits; on success the owner publishes Done (1), on init failure NeverDone (0) and returns `0x80020023` (TRY_AGAIN). SharpEmu's 0/1/2 values are no longer used. An out-of-range state returns POSIX `EINVAL` (22), matching shadPS4 and KytyPS5; null arguments keep the safe `INVALID_ARGUMENT` return.
- `scePthreadCondattrInit` / `Destroy`: init stores a pointer (from the sync-object arena, guest-readable) to an 8-byte struct `{int c_pshared; u32 c_clockid}` with the shadPS4 default (pshared 0, clock 0 = Realtime), not a synthetic sync handle. Destroy returns POSIX `EINVAL` (22) when the pointer argument or the stored pointer is null, clears `*attr` to 0 on success and drops the arena tracking. Null init pointer keeps the safe `INVALID_ARGUMENT` return (shadPS4 has no null check).
- `sceSysmoduleUnloadModule`: id 0 returns `0x805A1000`; an id marked loaded in `ModuleRegistry::loadedSysmodules_` is cleared and returns 0; a known but unloaded id returns `0x805A1001` (UNLOADED, shadPS4 `ORBIS_SYSMODULE_ERROR_UNLOADED`); an unknown id returns `0x805A1000` (shadPS4 `ORBIS_SYSMODULE_ERROR_INVALID_VALUE`). `sceSysmoduleLoadModule` and `sceSysmoduleLoadModuleInternal` now mark accepted ids loaded so load-then-unload returns 0. On Gen5, `sceSysmoduleLoadModule` accepts unknown IDs as synthetic stubs (SharpEmu/KytyPS5), which covers Wild Hearts `PPSA07837` module 0x132. The shadPS4 load count and dependency unload order are not modeled (partial).
- `sceKernelLoadStartModule`: shadPS4 error shapes: null path `0x8002000E` (EFAULT); empty path, nonzero flags or non-null options `0x80020016` (EINVAL); path length >= 0x400 `0x8002003F` (ENAMETOOLONG); unreadable path `0x80020101` (MEMORY_FAULT). An already-loaded module returns its handle and does not rerun init. `pRes` is written only when an initializer runs, so it stays untouched for existing and missing modules while dynamic loading is deferred (missing returns NOT_FOUND).
- `sceNpGetAccountCountryA`: kept the Kyty shape (zero the 4-byte country code and return `0x80550006` SIGNED_OUT). shadPS4 instead returns `0x80550006` without touching the country bytes; Kyty zeroing is safer for guest buffers and Kyty is the PS5 reference. `sceNpGetState` is unchanged (offline state 1, return 0), matching shadPS4.

Tests: `LayraPS5HleTests exports` covers Done, concurrent Wait via a blocking test scheduler, invalid state EINVAL, condattr pointer/destroy shapes, sysmodule unload cases and LoadStartModule error shapes; `LayraPS5LoaderTests --pthread-once` checks the done state (1); `trace-ring` and `--direct-reset` rerun unchanged. No retail software was run.

## Cycle 18 additions (VEX blend/hadd/insertf128, libSceAjm module exports)

Reached blockers from `LayraPS5.log` (runs between 00:17:59 and 00:21:19):

- `vblendps` (`C4 E3 79 0C` register form, PPSA03390 Atlas Fallen at `0x803881fd2`): VEX `VBLENDPS` now maps to `VectorMiscOp::Blend` with 32-bit elements (legacy `BLENDPS` already did). Blend lane masks now use imm8 bits 4..7 for the upper 128-bit lane of 256-bit `VBLENDPS`/`VBLENDPD`, and keep the per-lane `imm8[7:0]` repeat for `VPBLENDW`. Tests cover the reached VEX.128 encoding and a VEX.256 mask case.
- `vinsertf128` (`C4 C3 1D 18 E5 01`, PPSA07426 Hello Neighbor 2 at `0x8000e347b`): VEX `VINSERTF128` now shares the `VINSERTI128` decode/validation/execution path (it decodes as `vinsertf128 ymm4,ymm12,xmm13,1`). `VEXTRACTF128` is not added (not reached). Tests cover the reached encoding.
- `vhaddpd` (`C5 F9 7C C0`, PPSA02113 Werewolf at `0x800948d4b`): VEX `VHADDPD` now maps to `VectorMiscOp::HorizontalAdd` with double lanes. Other VEX horizontal/subtract forms are not added (not reached). Tests cover the reached encoding and upper-YMM clearing.

libSceAjm exports added in `src/libs/kernel/runtime_compat_exports.h` (Gen5, default registry total 472). The PPSA03130 Sniper run hit `sceAjmModuleRegister` (`Q3dyFuwGn64`, ctx 1 codec 1), `sceAjmModuleUnregister` (`Wi7DtlLV+KI`, ctx 1 codec 0x18 then 1) and `sceAjmFinalize` (`MHur6qCsUus`, ctx 1) as unresolved traps, then hung in the audio init path. Context ids handed out by `sceAjmInitialize` are now tracked and cleared by `RuntimeCompat::ResetProcessState` along with the id counter.

- `sceAjmModuleRegister`: unknown context returns `0x80930002` (INVALID_CONTEXT); codec not in the Kyty valid set {0,1,2,3,4,12,13,14,22,23,24} returns `0x80930005` (INVALID_PARAMETER); valid but unsupported codec (Kyty supported set {0,1,2,14,24}) returns `0x80930008` (CODEC_NOT_SUPPORTED); otherwise 0. The reserved word is ignored as in Kyty.
- `sceAjmModuleUnregister`: returns 0 for every call (Kyty always succeeds; shadPS4 validates the codec bound and returns `0x8093000A` for unregistered codecs, SharpEmu checks the context). The logged codec `0x18` (24) unregister succeeds, which shadPS4's codec <= 0x16 bound would reject; Kyty/SharpEmu both accept it.
- `sceAjmFinalize`: returns 0 and drops the context, so a later register on the same context returns `0x80930002`. Kyty returns 0; shadPS4/SharpEmu return `0x80930002` for an unknown context.

Differences from shadPS4/SharpEmu kept for reference: shadPS4 rejects codecs above `0x16` and reserved != 0, tracks registered codecs (`0x80930009` ALREADY_REGISTERED, `0x8093000A` NOT_REGISTERED) and returns errors from unregister/finalize; SharpEmu tracks per-context codec sets with `0x80930009` and validates the context in finalize/unregister. Kyty is the PS5 reference and its simpler shape is used. The 60 s PPSA03130 hang after these traps was cancelled by the user; this fix only removes the unresolved traps and has not been rerun against the title.

Other log runs: PPSA29344 and PPSA16527 fault dumps are analyzed in Cycle 19; PPSA05366 and PPSA23226 guest null/global faults; PPSA10635 and PPSA03016 `SELF header signature is not recognized`; PPSA14240 missing guest dependency `libRenoirCore.PS5`. These remain deferred.

Tests: `LayraPS5RecompilerTests.exe vex_gaps` covers the three reached encodings (metadata and execution); `LayraPS5HleTests.exe exports` covers register/unregister/finalize success and error paths plus reset clearing. Release build and focused tests pass. No retail software was run.

## Cycle 19 additions (pthread key numbering from PPSA16527 trace; fault-dump review)

Fault-dump review of the two remaining runs in `LayraPS5.log`:

- PPSA16527 SpongeBob SquarePants: The Cosmic Shake (guest fault at RIP `0x801d3d0d2`, block `0x801d3d0bf`, `mov rax, [r15]` with `r15=0`, read at address 0, registers `r12=0x4000dffdd0`, `rbx=0x4380dff800`). Its 256-entry HLE trace (entries `#8321`-`#8576`) is mostly `scePthreadSelf`/`scePthreadMutexLock`/`scePthreadMutexUnlock` traffic, with two `_write` calls (lengths `0x2f` and `0x7c`, both returning the length), two `sceKernelBatchMap` calls returning 0, and `scePthreadGetspecific(0)` returning 0 followed by `scePthreadSetspecific(0, 0x4000dffdd0)` returning `0xffffffff80020003` (INVALID_ARGUMENT). The failure is key 0: Layra's thread-specific keys were 1-based (first key 1) and rejected key 0, while shadPS4 (`pthread_spec.cpp`), KytyPS5 (`pthread.cpp`) and SharpEmu (`KernelPthreadExtendedCompatExports.cs`) all hand out 0 as the first key. `scePthreadKeyCreate`/`pthread_key_create` now allocate 0-based keys 0..511, and delete/get/set use the same 0-based range; out-of-range or unallocated keys still return `INVALID_ARGUMENT`/`EINVAL` and get returns 0. The key-0 create/get/set/delete/reuse test in `TestPthreadKeysAndTimedwait` now expects key 0. Whether this removes the guest fault is unverified; the next run is needed.
- PPSA29344 Beast of Reincarnation (guest fault at RIP `0x80012668c`, block `0x800126667`, `mov [rdi+0x10], rbx` with `rdi=0` loaded from `[0x80933F900]`). This run started after the PPSA03390 crash, so it also exercises the per-run state reset (including direct memory). The log shows fakelib `libSceAgcDriver`/`libSceAgc` skipped, `libc.prx`, `libSceRtc.sprx` and `libSceNpCppWebApi.prx` loaded and their `DT_INIT` initializers run, then the guest fault in main. The 256-entry trace (`#5182`-`#5437`) has mutex/self traffic, 15 mutex attr/init sequences, three `sceKernelCreateEventFlag` calls returning 0, two `sceKernelBatchMap` calls returning 0, and two `_write` calls returning their lengths; no HLE call in that window returns an error. Four earlier hits of unresolved NID `ZVw46bsasAk` (the same common unresolved import also seen in other title runs) appear in the run but are not in the final trace window. No direct-memory error or reset failure appears in the log. The null global `[0x80933F900]` is guest state; no small code fix is proven, so this fault stays deferred.

Tests: `LayraPS5HleTests.exe exports` includes the updated 0-based key cases. Build and focused tests pass; no retail software was run.

## Cycle 20 additions (launch trace summary, ZVw46bsasAk identification)

- `ZVw46bsasAk` is `sceNetEpollControl` in `libSceNet`: KytyPS5 `LIB_FUNC("ZVw46bsasAk", LibNet::NetEpollControl)` (`libNet.cpp:286`) -> `EpollControl` (`network.cpp:1678`); shadPS4 `sceNetEpollControl` export (`net.cpp:2947`) / handler (`net.cpp:1162`); SharpEmu `SysAbiExport` with `Nid = "ZVw46bsasAk"`, `ExportName = "sceNetEpollControl"`, `LibraryName = "libSceNet"`, Gen4|Gen5 (`NetExports.cs:1169`). In the PPSA29344 Beast run, `eboot.bin` imports it (`self_loader` unresolved line, import table target `0x34511797736`). The four `Unresolved import NID 'ZVw46bsasAk' at guest stub 0x7001b2000000` lines are emitted once per dispatch while the recompiler resolves the import table (three module `DT_INIT` initializers and the main dispatch), not on a guest call. No `Unresolved import hit` line and no trace entry for it exist; the log has no call site, arguments, or return-value store for it. The fault block loads `[0x80933F900]` into `rdi` and stores `[rdi+0x10]`; `sceNetEpollControl` returns an int status and reads (does not write) its optional event pointer, so it has no output-pointer path to that global. Reference shape: `int sceNetEpollControl(int eid, int op, int socketId, const NetEpollEvent* event)`; ops ADD=1/MOD=2/DEL=3; 24-byte event `{u32 events; u32 reserved; u64 ident; u64 data/union}`; event required for ADD/MOD and forbidden for DEL; invalid op/event -> `0x80410116` (EINVAL), unknown epoll/socket -> `0x80410109` (EBADF), duplicate ADD -> `0x80410111` (EEXIST), missing registration MOD/DEL -> `0x80410102` (ENOENT); success 0. KytyPS5 and SharpEmu agree on those errors; SharpEmu also returns `0x8041010e` (EFAULT) on an unreadable event. shadPS4 differs: EINVAL also for `events == 0`, epoll as target -> EPERM, MOD on missing registration auto-adds, DEL on missing registration returns EBADF.
- Beast `_write` text: `_write` (`FxVZqBAA7ks`) copies guest bytes directly to host stdout/stderr and logs only arguments. The Beast trace has two writes to fd 1 (`#5427` len `0x52`, `#5434` len `0x7c`, both returning the length); their buffer text was never written to the log. The only bytes recoverable from the trace are stale argument registers at `#5433`: `rdx=0x6973736120796461` + `rcx=0x64656e67` = `ady assigned` (a fragment, likely of `already assigned`). The full guest text needs a stdout capture or a future `_write` log of the buffer.
- `HleTraceRing` now keeps whole-run summary maps in addition to the 256-entry ring. `DumpLast` prints, after the ring entries, `HLE trace summary: unresolved hits=...` with one line per NID (`nid`, known `name` or `<unknown>`, `count`) and `HLE trace summary: HLE error returns=...` with one line per name/NID (`name`, `nid`, `lib`, `count`, `returns=code:count,...`). Error returns are negative sign-extended values or zero-extended 32-bit codes with bit 31 set. Known names come from recorded resolved calls or the optional name argument. `Reset()` clears all summary state. Tests in `TestHleTraceRing` call two unresolved stubs and two error-returning stubs, add one unresolved hit with a known name, and check grouped counts, names, return codes, and summary placement after the entries.

Tests: `LayraPS5HleTests.exe trace-ring` passes; Release build of `LayraPS5HleTests` and `LayraPS5` passes. No retail software was run.

## Cycle 21 additions (setup warning dedupe, guest write capture, Beast xref blocked)

- Unresolved import setup warnings now come from the loader once per run per module+NID and use the label `Import setup warning: module '...' NID '...' ... This is a setup warning, not an unresolved import hit.` The recompiler and direct-execution backends no longer log per-dispatch `Unresolved import NID ...` setup lines. Actual unresolved hits still log `Unresolved import hit: NID ...` and still count in the launch summary; `TestRecompilerProductionGuestIntegration` checks one setup warning, one hit, and no per-dispatch setup line across initializer and entry dispatches.
- Guest writes to fd 1 and 2 through `_write` (`FxVZqBAA7ks`) and `write` (`FN4gaPmuFV8`) now log `GUEST_WRITE` diagnostic evidence with `fd`, `bytes`, and `text="..."`. Text is escaped (`\n`, `\r`, `\t`, `\\`, `\"`, and `\xNN` for non-printable bytes), capped at the first 512 input bytes, and marked `truncated=1 shown_bytes=512` when longer. `LayraPS5GuestFsAbiTests` checks a string with a newline and `0x01` byte, plus a 516-byte write with a dropped tail.
- Beast `PPSA29344` global `0x80933F900` xref and `[rdi+0x10]` at fault RIP `0x80012668c`: static analysis is still blocked because `F:/PS5/PPSA29344-app0/eboot.bin` is not present in this environment. No xref, object-type, or init-path evidence is recorded yet.
- `sceNetEpollControl` (`ZVw46bsasAk`) remains unimplemented by request; its documented shape in Cycle 20 is unchanged until a log reaches the call.

## Cycle 22 additions (sceRtcGetCurrentClockLocalTime, sceUltInitialize)

Reached blockers from `LayraPS5 Elden Ring Test.log` and `LayraPS5 other titles.log` (runs between 21:35:34 and 21:39:55).

- Wild Hearts (`PPSA07837`) now passes `sceSysmoduleLoadModule(0x132)` through the Gen5 synthetic stub and reaches unresolved NID `hZIg1EWGsHM` (`libSceUlt`, call #7134 with `rdi=1`), then calls `sceKernelDebugRaiseExceptionOnReleaseMode(0xa0020002)` and exits. Added `hZIg1EWGsHM` `sceUltInitialize` for Gen4/Gen5: every argument register is ignored and the handler returns 0. Shape from SharpEmu `Ult/UltExports.cs` (`UltInitialize` returns `ctx.SetReturn(0, long)`) and KytyPS5 `libUlt.cpp` (`UltInitialize` returns OK); shadPS4 `aerolib.inl` registers the same NID as a stub. No other `libSceUlt` exports are added (not reached).
- Hello Neighbor 2 (`PPSA07426`) and Werewolf (`PPSA02113`) now pass the memory-source `PUSH` (old RIPs `0x8037d7762` and `0x802b54311` no longer appear) and reach unresolved NID `ZPD1YOKI+Kw` (`libSceRtc`, call #159046 and #146654). After the NOT_FOUND return both write `LowLevelFatalError [File:Unknown]` plus `Invalid Date values. Y:0, M:0, D:0, H:0, M:0, S:0, Ms:0` and fault on a null pointer in the error path. Added `ZPD1YOKI+Kw` `sceRtcGetCurrentClockLocalTime` for Gen4/Gen5: null pointer returns `0x80B50002`; otherwise it writes the 16-byte local calendar time (`u16` year, month, day, hour, minute, second; `u32` microsecond) and returns 0; an unwritable pointer returns `ORBIS_GEN2_ERROR_MEMORY_FAULT`. Shape from SharpEmu `Rtc/RtcExports.cs`, KytyPS5 `libRtc.cpp` and shadPS4 `rtc.cpp`, which all agree on the 16-byte layout and local-time fields. Other `libSceRtc` exports (for example `sceRtcGetCurrentClock`) are not added (not reached).
- Elden Ring (`PPSA04610`) now passes `vblendpd` at RIP `0x801079fb4`, completes the `libc.prx` and `libSceNpCppWebApi.prx` DT_INIT initializers and runs the process entry for about 4.2 s (100,000,000 instructions), then stops with `Recompiler instruction budget exhausted at RIP 0x802a6f8cc`. This is the recompiler's host-side instruction budget, not a guest API blocker; neither SharpEmu, KytyPS5 nor shadPS4 defines a shape for raising it. The existing `LAYRA_INSTRUCTION_BUDGET` variable can raise it for a diagnostic run, but the default is left unchanged here. Superseded by Cycle 23: the budget is now a resumable slice with spin detection.

Unchanged blockers in the same batch: A Plague Tale: Requiem fault at RIP `0x8016f8dd7`; Atlas Fallen unresolved `S7QTn72PrDw` / `ZP4e7rlzOUk` / `F0Y42t-3e18` then fault at `0x803d1e516` (plus worker thread budget stop at `0x803d53140`); Beast of Reincarnation fault at `0x80012668c`; Black Myth: Wukong fault at `0x802bb77d3`; Demeo missing `opus_egpv.prx`; Spider-Man 2 unresolved `4h6F1LLbTiw` then fatal `0xa002000e`; `PPSA14240` missing `EOSSDK-PS5-Shipping.debug_prx`; Sniper Ghost Warrior Contracts 2 decode failure `lea eax, [ecx-0x1010101]` at RIP `0x80802360f` then user cancel; SpongeBob SquarePants fault at `0x801d3d0d2` after the MallocBinned3 canary messages.

Tests: `TestInitClusterHandlers` covers `sceUltInitialize` with Wild Hearts argument registers and repeated calls, plus `sceRtcGetCurrentClockLocalTime` null, valid 16-byte local time fields and unmapped output pointer. Release build of `LayraPS5`, `LayraPS5RecompilerTests` and `LayraPS5HleTests`, and `LayraPS5HleTests exports` pass. No retail software was rerun after these changes.

## Cycle 23 additions (resumable instruction slices, spin detection)

Evidence from `LayraPS5 Elden Ring Test.log` (21:35 run):

- Instructions: 100,000,000 guest instructions in the process-entry dispatch; entry start 21:35:53.319, stop 21:35:57.577 (about 4.26 s). HLE call count: not logged (0 `HEARTBEAT` lines, 0 `HLE_TRACE` dumps, 0 ring entries; the old budget failure was a `BackendFailure` and did not dump the ring). Thread count: 1 (primary handle=1; 0 `Created guest thread` lines). RIP at stop: `0x802a6f8cc`. Heartbeat progress before stop: none (the 5 s beat never fired). Whether the guest was spinning on a mutex, condition variable, time source, or a plain loop cannot be proven from this log; the new slice progress log and spin report must supply that evidence on the next run.
- Oracle comparison (earlier comparisons of the same profile in this project; the SharpEmu and KytyPS5 log files are no longer present in `C:/Users/kevin/Downloads`): KytyPS5 reached guest thread creation (`FD4JobWorker:0` at line 1373, `00:00:00.720`; 93 `PthreadCreate` calls total). SharpEmu scheduled 111 guest threads (first `Core.Logging.BackgroundStrategy`), reached VideoOut (SDL3 window, Vulkan VideoOut ready, splash and first guest frame 3840x2160) and AGC (first `agc.create_shader`, 761 programs). The current Layra Elden Ring run reached none of these: no guest thread creation, no VideoOut or AGC export hits (registration lines and module dependency lines only). Atlas Fallen check: worker handle=7 at RIP `0x803d53140` hit the same 100M budget stop at 21:37:26.219 and failed while the main thread kept running (worker failure is non-fatal). With this change that worker resumes in another slice; a true stall stops with a spin report.
- No guest wait is named as the cause for `0x802a6f8cc`: there is no HLE call, heartbeat, or ring evidence at that RIP in the current log. The budget default is not raised.

Change:

- The recompiler budget is now a resumable slice: `CpuExecutionOptions::instructionSlice` (default 100,000,000; `LAYRA_INSTRUCTION_SLICE`, legacy `LAYRA_INSTRUCTION_BUDGET` also read). At a slice boundary the recompiler logs a `RECOMPILER` "Instruction slice ... complete at RIP ..." line with instructions, total, HLE call count, RIP range, stalled slices and thread, calls `std::this_thread::yield()`, and resumes dispatch at the same guest RIP. A single block can overshoot the slice size so dispatch never pauses inside a block.
- Spin detection: `CpuExecutionOptions::spinSliceLimit` (default 4 consecutive stalled slices = 400,000,000 instructions at the default slice; `LAYRA_SPIN_SLICES`). A slice stalls when its HLE call delta is 0, its min/max RIP range equals the previous slice's range, and the other live guest threads' state/RIP snapshot does not change. At the limit the dispatcher logs a `Guest spin detected ...` report with the RIP range and last HLE call, dumps the ring's last entries with `HleTraceRing::DumpLast`, and stops with `BackendFailure`.
- Diagnostic session options now record `instruction_slice` and `spin_slice_limit`.

Tests: `LayraPS5RecompilerTests.exe budget` covers slice progress logging, host yield, spin report with RIP range and last-call ring dump; `budget_resume` covers linear code crossing slices by RIP range and a loop whose HLE calls count as progress; `calls` covers unbounded recursion stopped by spin detection with cache reuse; `LayraPS5HleTests.exe exports` covers the renamed slice option in the locale stub test. Release build and focused tests pass. No retail software was rerun after these changes.

## Cycle 24 additions (Elden Ring flexible memory map, vroundpd, share screenshot overlay)

New log runs (`LayraPS5 Elden Ring test.log` and `LayraPS5.log`, 22:23-22:30):

- Elden Ring (`PPSA04610`) confirms the Cycle 23 resumable slices in a retail run: slices 1-3 complete at RIP `0x802a6f8cc`, `0x802a6f833` and `0x802a6f909` with `total_instructions=299999987`, `stalled_slices=0`, and each slice logs `yielding host thread, resuming at the same RIP`. Heartbeats show 1 thread at beat 1 (`last_hle=pthread_mutex_unlock`) and beat 2 (`last_hle=pthread_cond_broadcast`). The run creates guest thread handle=2 (`entry=0x802a0c230`) at 22:30:13.869. No "Guest spin detected" line appears in either log.
- Elden Ring then hits unresolved NID `IWIBBdTHit4` 7 times from thread=1 with arguments `rdi=stack output pointer`, `rsi=0x800000..0x5800000`, `rdx=3` (read/write), `rcx=0`, returning the unresolved default `0x80020002`. Local reference code identifies it: KytyPS5 `LIB_FUNC("IWIBBdTHit4", Memory::KernelMapFlexibleMemory)` (`libKernel.cpp:3188`), shadPS4 `lib.Export<&sceKernelMapFlexibleMemory>("IWIBBdTHit4")` (`memory.cpp:966`) with `sceKernelMapFlexibleMemory -> sceKernelMapNamedFlexibleMemory(..., "anon")`, and SharpEmu `KernelMapFlexibleMemory` -> `KernelMapNamedFlexibleMemory`. KytyPS5 and SharpEmu also map `4h6F1LLbTiw` to the same four-argument flexible map; `LayraPS5.log` shows one reached call in PPSA03016 (`rdi=0x7ffff01ffe78`, `rsi=0xe00000`, `rdx=3`, `rcx=0x8000`) and import setup warnings in four titles. After the unresolved hits, Elden Ring logs guest thread handle=2 failed and main faults at `0x800fc0960` (`mov rax, [rcx-0x18]`, `rcx=0`, object at `0x804d65cd8` all zero). Whether the map export removes this fault is unverified until the next run.
- `LayraPS5.log` contains ten title runs. Two titles reach a new CPU decode stop: PPSA07426 at RIP `0x803740dab` and PPSA02113 at RIP `0x802ac6aef`, both `bytes=c4 e3 79 09 c0 01` (`vroundpd xmm0,xmm0,1`, VEX.128, 66 prefix, map 0F3A). `ROUNDPS`/`VROUNDPS` already had a tested path; `ROUNDPD`/`VROUNDPD` did not.
- PPSA07837 hits unresolved NID `T64o-315wbg` once (`rdi=0x7ffff01fd3e0`, `rsi=0x2e`, `rdx=0x3f8`, `rcx=1`) and then raises `sceKernelDebugRaiseExceptionOnReleaseMode` with `error=0xa0020002` (guest requested exit). KytyPS5 `LIB_FUNC("T64o-315wbg", Share::ShareSetScreenshotOverlayImage)` (`libShare.cpp:239`) and SharpEmu `SharingSetScreenshotOverlayImage` export return OK; shadPS4 lists it as a stub. Local references do not name a fix for `0xa0020002`, so that fatal stays deferred.
- Other runs repeat already-deferred blockers: PPSA05366 fault `0x8016f8dd7`; PPSA03390 (Atlas Fallen) slices 1-2 complete at `0x803d53140` with `stalled_slices=0`, repeats unresolved `ZP4e7rlzOUk`/`S7QTn72PrDw`/`F0Y42t-3e18`, then guest fault `0x803d1e516`; PPSA29344 fault `0x80012668c`; PPSA23226 fault `0x802bb77d3`; PPSA10635 missing `opus_egpv.prx`; PPSA03016 fatal `0xa002000e`; PPSA14240 missing `EOSSDK-PS5-Shipping.debug_prx`; PPSA03130 `lea eax, [ecx-0x1010101]` at `0x80802360f`; PPSA16527 fault `0x801d3d0d2`.

Changes:

- `sceKernelMapFlexibleMemory` (`IWIBBdTHit4`) and `sceKernelMapNamedFlexibleMemoryInternal` (`4h6F1LLbTiw`) are now registered in `libKernel` and call the existing `MapFlexibleMemoryCore` with `requireName=false`: same flexible pool, 16 KiB alignment, protection and flag checks, no name argument.
- `ROUNDPD`/`VROUNDPD` now decode to `GuestOpcode::Roundpd`. Legacy `ROUNDPD` uses host SSE4.1 `roundpd`; VEX forms use `vroundpd` for VEX.128/256 register or memory sources with the imm8 rounding control, and VEX.128 clears the upper YMM half. Block validation accepts the same vector/memory source widths as `ROUNDPS`.
- `sceShareSetScreenshotOverlayImage` (`T64o-315wbg`) is registered in `libSceShareUtility` and returns `ORBIS_GEN2_OK`, matching KytyPS5 and SharpEmu.

Tests: `LayraPS5RecompilerTests.exe vex_gaps` covers the exact reached vroundpd encoding (metadata, floor values, upper-YMM clearing), VEX.256 nearest-even and memory ceiling forms plus legacy ROUNDPD; `LayraPS5HleTests.exe exports` covers `IWIBBdTHit4`, `4h6F1LLbTiw` (including the `0x8000` flag and ignored R8 name) and `T64o-315wbg`. Release build and focused tests pass. No retail software was rerun after these changes.

## Cycle 25 additions (VEX MXCSR store/load, scalar rounding converts, 256-bit CVTDQ2PS, RTC tick, pthread getprio)

New log run (`LayraPS5.log`, 22:58-23:04, 24558 lines) after commit `6953ce6`:

- Cycle 24 changes move the retail stops forward. Elden Ring (`PPSA04610`) no longer hits unresolved `IWIBBdTHit4`; it completes slices 1-3 at RIP `0x802a6f8cc`, `0x802a6f833` and `0x802a6f909` (`total_instructions=299999987`, `stalled_slices=0`), creates guest threads handles 3-16 (`entry=0x802a0c230`), and stops at decode failure RIP `0x801a4db06` bytes `c5 f8 ae 5d f4` (`vstmxcsr dword ptr [rbp-0xc]`).
- PPSA07426 and PPSA02113 pass the Cycle 24 `vroundpd` stop and reach decode failure `vcvtss2si`: RIP `0x802a2733a` bytes `c5 fa 2d 1d 9a 27 f1 03` (PPSA07426) and RIP `0x801e1769f` bytes `c5 7a 2d 2d e1 7f 8a 02` (PPSA02113). Both are VEX.128.F3.0F.W0 2D with a 32-bit GPR destination and a 32-bit memory source; PPSA02113 prints its memory-range and FBootAllocator lines before the stop.
- PPSA03016 passes the Cycle 24 `4h6F1LLbTiw` unresolved hit and the old fatal `0xa002000e`; it now stops at translator rejection RIP `0x8049eafea` bytes `c4 41 7c 5b d9` (`vcvtdq2ps ymm11, ymm9`): the validator accepted only XMM/128-bit forms.
- PPSA07837 passes the Cycle 24 `T64o-315wbg` unresolved hit; no unresolved hit remains in that run. It now takes a checked guest read fault at RIP `0x8033e3813` (`mov r14, [rax+0xc0]`, `rax=0` loaded from `[0x806692B30]`). No HLE call names a fix for this null global, so it stays deferred.
- New unresolved NIDs, identified in the local references: `8w-H19ip48I` = `sceRtcGetTick` (KytyPS5 `libRtc.cpp:552` / `RtcGetTick`, shadPS4 `rtc.cpp:1225`, SharpEmu `RtcExports.cs:411`), reached once in PPSA04610 (`rdi=0x7ffff01ffb88`, `rsi=0x7ffff01ffb80`) and twice in PPSA07426; `1tKyG7RlMJo` = `scePthreadGetprio` (KytyPS5 `libKernel.cpp:3303` / `kernel/pthread.cpp:3459`, shadPS4 `pthread.cpp:1586`, SharpEmu `KernelPthreadExtendedCompatExports.cs:339`), reached 14 times in PPSA04610 (`rdi=3`, output pointer on stack), each returning the unresolved default `0x80020002`.
- Atlas Fallen (`PPSA03390`) is unchanged: slices 1-2 complete at RIP `0x803d53140` with `stalled_slices=0`, unresolved `ZP4e7rlzOUk` (`sceSaveDataMount3` in KytyPS5 `libSaveData.cpp:1403`, shadPS4 `aerolib.inl`, SharpEmu `SaveDataExports.cs:971`), `S7QTn72PrDw` (`sceNpDeleteRequest` in KytyPS5 `libNet.cpp:370`, shadPS4 `np_manager.cpp:1243`, SharpEmu `NpManagerExports.cs:104`) and `F0Y42t-3e18` (`sceAgcDriverInitResourceRegistration` in KytyPS5 `libAgcDriver.cpp:209` / `agc.cpp:1618`, shadPS4 `aerolib.inl`, SharpEmu `AgcExports.DriverResources.cs:170`), then guest fault `0x803d1e516`. These stay deferred: Layra has no save-data mount backend, and the later fault is not proved to be caused by those calls.
- Other runs repeat already-deferred blockers: PPSA05366 fault `0x8016f8dd7`; PPSA29344 (twice) and PPSA23226 MallocBinned3 canary messages then faults `0x80012668c` / `0x802bb77d3`; PPSA16527 fault `0x801d3d0d2`; PPSA10635 missing `opus_egpv.prx`; PPSA14240 missing `EOSSDK-PS5-Shipping.debug_prx`; PPSA03130 `lea eax, [ecx-0x1010101]` at `0x80802360f`. No guest spin report appears in the log.

Changes:

- The decoder maps VEX `VLDMXCSR`/`VSTMXCSR` onto the existing `Ldmxcsr`/`Stmxcsr` opcodes. They use the existing guest-MXCSR state path; the emitter gates them with the same host AVX check as other VEX instructions.
- `CVTSS2SI`/`VCVTSS2SI` and `CVTSD2SI`/`VCVTSD2SI` decode to new `GuestOpcode::Cvtss2si`/`Cvtsd2si`. The validator accepts an XMM or 32/64-bit memory source and a 32/64-bit GPR destination. The emitter uses host `cvtss2si`/`cvtsd2si` (and truncating forms for the existing opcodes), so the active host MXCSR applies the guest rounding mode; the GPR destination needs no upper-YMM clear.
- `CVTDQ2PS`/`CVTTPS2DQ`/`CVTPS2DQ` validation and VEX emission now accept VEX.256 YMM destinations with YMM or 256-bit memory sources, using 256-bit load/convert/store. `Cvtps2dq` was also added to the emitter dispatch; its validator and emitter case already existed but the dispatcher omitted it.
- `sceRtcGetTick` (`8w-H19ip48I`) is registered in `libSceRtc`. It reads the 16-byte calendar date, validates year/month/day (Gregorian leap years)/hour/minute/second/microsecond with the shared codes `0x80B50002` and `0x80B50008`-`0x80B5000E`, converts with the KytyPS5/SharpEmu day formula (`((146097*c)>>2)+((1461*ya)>>2)+(153*m+2)/5+day-307` days plus microseconds), and writes the 8-byte tick. Unreadable or unwritable guest pointers return `ORBIS_GEN2_ERROR_MEMORY_FAULT`.
- `scePthreadGetprio` (`1tKyG7RlMJo`) is registered in `libKernel`. Null handle or output pointer returns `ORBIS_GEN2_ERROR_INVALID_ARGUMENT` (matching Layra's `scePthreadSetprio` and SharpEmu); the handler returns the per-handle priority stored by `scePthreadSetprio` or the reference default 700, writes the `int32` and returns 0, and returns `ORBIS_GEN2_ERROR_MEMORY_FAULT` for an unwritable pointer.

Tests: `LayraPS5RecompilerTests.exe vex_gaps` covers the exact reached `vstmxcsr` and `vcvtss2si` metadata, VEX `vstmxcsr`/`vldmxcsr` execution, `vcvtss2si` nearest-even/guest-rounding/memory-source results, legacy `cvtsd2si`, and the exact `vcvtdq2ps ymm11, ymm9` eight-lane result; `LayraPS5HleTests.exe exports` covers `sceRtcGetTick` nulls, leap day, Unix-epoch tick value, microseconds, invalid month/day and memory faults, plus `scePthreadGetprio` null arguments, default 700, stored `scePthreadSetprio` value and unwritable output pointer. Release build and focused tests pass. No retail software was rerun after these changes.

## Cycle 26 additions (CDQ/CWD, VEX packed min/max, RTC set tick)

New log run (`LayraPS5.log`, 23:27-23:32, 22178 lines) after commit `d3b3609`:

- Cycle 25 changes move the retail stops forward. Elden Ring (`PPSA04610`) no longer hits unresolved `8w-H19ip48I` (`sceRtcGetTick`) or `1tKyG7RlMJo` (`scePthreadGetprio`) and passes the old `vstmxcsr` stop: it completes slices 1-3 at RIP `0x802a6f8cc`, `0x802a6f833` and `0x802a6f909` (`total_instructions=299999987`, `stalled_slices=0`), creates 15 guest threads (handles 2-16, entry `0x802a0c230`), and reaches 352173210 instructions before a new unresolved hit. It then stops at decode failure RIP `0x80195c6f1` bytes `99` (`cdq`).
- PPSA07426 passes the Cycle 25 `vcvtss2si` stop and stops at decode failure RIP `0x802a278b1` bytes `c4 c2 79 39 c5` (`vpminsd xmm0, xmm0, xmm13`, VEX.128). The run has no unresolved hits; its trace summary shows 18 HLE error returns from `sceKernelAllocateMainDirectMemory` (`0x80020023`).
- PPSA02113 passes the Cycle 25 `vcvtss2si` stop and stops at decode failure RIP `0x8008936a9` bytes `c4 e2 75 3e d5` (`vpmaxuw ymm2, ymm1, ymm5`, VEX.256; byte `0x75` sets VEX.L=1). The run has no unresolved hits; `sceKernelAllocateMainDirectMemory` returns `0x80020023` 18 times, `sceKernelStat` fails 4 times and `_open` fails once.
- PPSA03016 passes the Cycle 25 `vcvtdq2ps ymm11, ymm9` stop and runs about 953638 instructions with no unresolved hits and no HLE error returns. It then takes a checked guest read fault at RIP `0x80497124c` (`movsxd rbx, dword ptr [rax]` with `rax=1`). No HLE call explains the bad pointer, so it stays deferred.
- New unresolved NID `ueega6v3GUw` = `sceRtcSetTick` (KytyPS5 `libRtc.cpp:131` / export line 558, shadPS4 `rtc.cpp:948` / export line 1239, SharpEmu `RtcExports.cs:631-660`), reached once in Elden Ring at return `0x802ac1d92` with `rdi=0x7ffff01ffb40` (date out) and `rsi=0x7ffff01ffb38` (tick in); the call returned the unresolved default `0x80020002`.
- Other runs repeat already-deferred blockers: Atlas Fallen (`PPSA03390`) now completes 3 slices at RIP `0x803d53140` (`total_instructions=299999995`, `stalled_slices=0`) with the same unresolved NIDs `ZP4e7rlzOUk` (`sceSaveDataMount3`, 2 hits), `S7QTn72PrDw` (`sceNpDeleteRequest`, 1 hit) and `F0Y42t-3e18` (`sceAgcDriverInitResourceRegistration`, 1 hit), then fault `0x803d1e516`; PPSA05366 fault `0x8016f8dd7`; PPSA29344 MallocBinned3 canary then fault `0x80012668c`; PPSA23226 MallocBinned3 canary then fault `0x802bb77d3`; PPSA16527 now also prints the MallocBinned3 corruption canary before fault `0x801d3d0d2`; PPSA07837 fault `0x8033e3813`; PPSA10635 missing `opus_egpv.prx`; PPSA14240 missing `EOSSDK-PS5-Shipping.debug_prx`; PPSA03130 `lea eax, [ecx-0x1010101]` at `0x80802360f` (that run was cancelled cooperatively after the stop). No guest spin report appears in the log.

Changes:

- `CDQ` and `CWD` decode to new `GuestOpcode::Cdq`/`Cwd` operand-less opcodes. The emitter runs the host sign-extension instructions: CDQ writes EDX and zero-extends into RDX; CWD writes DX only and keeps the upper 48 bits of RDX.
- The decoder maps the full VEX packed min/max family (`VPMINSB/W/D`, `VPMINUB/UW/UD`, `VPMAXSB/W/D`, `VPMAXUB/UW/UD`) to the existing `VectorMisc` `PMin`/`PMax` helper path with the signed/unsigned flag and element width. Legacy `PMINSD`/`PMAXSD` keep their existing opcodes. VEX.128 and VEX.256 use the existing helper width handling, so VEX.128 clears the upper YMM half and VEX.256 processes all lanes.
- `sceRtcSetTick` (`ueega6v3GUw`) is registered in `libSceRtc`. Null date or tick pointer returns `0x80B50002`. The handler reads the 8-byte tick, applies the KytyPS5/shadPS4/SharpEmu inverse day formula, rejects a converted year outside 1..9999 with `0x80B50003` (KytyPS5; SharpEmu uses `0x80B50004`) and writes the 16-byte calendar date. Unreadable tick or unwritable date pointers return `ORBIS_GEN2_ERROR_MEMORY_FAULT`.

Tests: `LayraPS5RecompilerTests.exe cwde` now covers CDQ positive/negative results, CWD partial RDX update and decode metadata; `vex_gaps` covers the exact reached PPSA02113 `vpmaxuw ymm2, ymm1, ymm5` VEX.256 metadata and eight-lane unsigned maximum, plus the exact reached PPSA07426 `vpminsd xmm0, xmm0, xmm13` VEX.128 metadata and signed minimum with upper-half clearing; `LayraPS5HleTests.exe exports` covers `sceRtcSetTick` null arguments, Unix epoch date, day/time/microsecond split, leap-day round trip with `sceRtcGetTick`, unreadable tick pointer and unwritable date pointer. Release build and focused tests pass. No retail software was rerun after these changes.

## Cycle 27 additions (RDTSCP, 32-bit guest addressing, AIO/APR/HideSplash/NP/AGC exports)

New per-title logs in `C:/Users/kevin/Downloads` (`LayraPS5-<TitleId>.log`, 2026-12-30 01:03-01:09) after commit `360f092`:

- Per-title logging works: each run writes its own `LayraPS5-<TitleId>.log`. The failed Demeo load uses the fallback name `LayraPS5-Demeo_-_PPSA10635.log`, the failed PPSA14240 load uses `LayraPS5-PPSA14240-app.log`, and `LayraPS5.log` keeps GUI startup lines only.
- Elden Ring (`PPSA04610`) passes the Cycle 26 stops and runs about 10 s, then stops at decode failure RIP `0x801a4d180` bytes `0f 01 f9` (`rdtscp`).
- PPSA03130 reaches the same `lea eax, [ecx-0x1010101]` instruction from a guest worker: thread 13 fails with `Decode failure at RIP 0x80802360f bytes=67 8d 81 ff fe fe fe reason=Only 64-bit guest memory addressing is supported. (lea eax, [ecx-0x1010101])`. The main thread then waits in `hle:pthread_cond_wait`; the run stays frozen (`frozen=1`, 15 threads) until the user cancels it at 01:08:38.
- PPSA07426 and PPSA02113 pass the Cycle 26 VEX stops, run the init chain, print `GEngineLoop.PreInit Failed!` and raise `sceKernelDebugRaiseExceptionOnReleaseMode(0xa0020005)`. On the way they hit unresolved NIDs `nu4a0-arQis` (`sceKernelAioInitializeParam`), `vYU8P9Td2Zo` (`sceKernelAioInitializeImpl`, `rsi=0x3c`), `gEpBkcwxUjw` (`sceKernelAprResolveFilepathsToIdsAndFileSizes`, 2-3 hits) and `Vo5V8KAwCmk` (`sceSystemServiceHideSplashScreen`).
- Atlas Fallen (`PPSA03390`) hits unresolved `ZP4e7rlzOUk` (`sceSaveDataMount3`, 2 hits), `S7QTn72PrDw` (`sceNpDeleteRequest`, `rdi=1`) and `F0Y42t-3e18` (`sceAgcDriverInitResourceRegistration`, `rdi=0x27b963020`, `rsi=0x200000`, `rdx=0x20`), then takes the same fault at `0x803d1e516`.
- Other runs repeat already-deferred blockers: PPSA03016 fault `0x80497124c`; PPSA05366 fault `0x8016f8dd7`; PPSA29344/PPSA23226/PPSA16527 MallocBinned3 canary then faults `0x80012668c`/`0x802bb77d3`/`0x801d3d0d2`; PPSA07837 fault `0x8033e3813`; Demeo missing `opus_egpv.prx`; PPSA14240 missing `EOSSDK-PS5-Shipping.debug_prx`.

Changes:

- `RDTSCP` (`0f 01 f9`) decodes to new `GuestOpcode::Rdtscp`. The executor runs host `__rdtscp` and writes EAX, EDX and ECX; the 32-bit writes zero-extend RAX, RDX and RCX.
- The 0x67 address-size override is now accepted for guest memory operands (`GuestOperand::address32`). Effective-address computation in the C++ helpers and in the emitted fast path uses 32-bit arithmetic (wrap modulo 2^32) and zero-extends the result before any FS/GS base. 16-bit addressing and 32-bit IP-relative base forms stay rejected.
- `sceKernelAioInitializeParam` (`nu4a0-arQis`) zeroes the 0x3C-byte init block; null returns `INVALID_ARGUMENT`, unwritable returns `MEMORY_FAULT`. `sceKernelAioInitializeImpl` (`vYU8P9Td2Zo`) returns `INVALID_ARGUMENT` for a null block or a size below 0x3C, else 0. Shapes: SharpEmu `KernelRuntimeCompatExports.cs` with KytyPS5 `libKernel.cpp`.
- `sceSystemServiceHideSplashScreen` (`Vo5V8KAwCmk`) is registered for `libSceSystemService` Gen4/Gen5 returning 0 (KytyPS5 `libSystemService.cpp`, SharpEmu `SystemServiceExports.cs`, shadPS4 aerolib). `SystemServiceExports::RegisterExports` is now called by the runtime and registers only this verified export; the other candidates stay withheld.
- `sceKernelAprResolveFilepathsToIdsAndFileSizes` (`gEpBkcwxUjw`) is registered by `KernelFileExports` for Gen4/Gen5 following SharpEmu `KernelMemoryCompatExports.cs`: it validates the path list, count and sizes pointer, resolves each guest path through the mounted guest filesystem, and writes a stable synthetic file id and host size. On the first miss it writes size 0, id `0xFFFFFFFF` and the failing index, sets errno ENOENT and returns -1. Guest read/write faults report EFAULT with `MEMORY_FAULT`; invalid arguments report EINVAL with `INVALID_ARGUMENT`. No other APR consumer uses the synthetic ids yet.
- `sceNpDeleteRequest` (`S7QTn72PrDw`) is registered for `libSceNpManager`; it drops the stored async request result and returns 0 (SharpEmu `NpManagerExports.cs`). KytyPS5 and shadPS4 return REQUEST_NOT_FOUND for unknown ids; the reached call deletes id 1 created by Layra's `sceNpCreateAsyncRequest`.
- `sceAgcDriverInitResourceRegistration` (`F0Y42t-3e18`) is registered for `libSceAgcDriver` Gen5; it validates the memory range and owner count (`INVALID_ARGUMENT` otherwise), logs the first hit and returns 0 (SharpEmu `AgcExports.DriverResources.cs`). Layra's AGC driver state still has no resource table.
- `sceSaveDataMount3` (`ZP4e7rlzOUk`) stays deferred: no save-data mount storage is modeled; it remains an unresolved hit in PPSA03390.

Tests: `LayraPS5RecompilerTests.exe rdtscp` covers decode metadata, host timestamp and EAX/EDX/ECX zero-extension; `LayraPS5RecompilerTests.exe addr32` covers the exact reached `67 8d 81 ff fe fe fe` decode and wrapped LEA results plus emitted load/store/scaled-index fault addresses that prove the 32-bit truncation; `LayraPS5HleTests.exe exports` covers the AIO pair, HideSplashScreen, APR resolve success/miss/invalid-argument shapes, NpDeleteRequest result clearing and AgcDriverInitResourceRegistration validation. Release build and focused tests pass. No retail software was rerun after these changes.

## Licensing

LayraPS5 source files retain their `GPL-2.0-or-later` notices. SharpEmu was used as a local architectural and symbol-reference source; Phase 2 changes do not copy SharpEmu implementation bodies. Keep attribution and license headers intact if future work ports any implementation details.
