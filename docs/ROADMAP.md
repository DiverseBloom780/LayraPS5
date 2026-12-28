# Roadmap

## Completed groundwork (existing repository)

- SELF/ELF loader, module/dependency handling, relocation and initializer flow.
- Runtime lifecycle and HLE export registry.
- Guest static TLS contexts and `runtime_guest_tls_continuity` acceptance fixture.
- Native direct execution and virtual memory support, with known platform and FS/HLE limitations.
- Backend-neutral `ICpuBackend` contract introduced in this review; native backend remains default.
- Experimental Zydis/AsmJit block recompiler with direct relative CALL/RET, bounded 64-bit integer and memory operations, PUSH/POP, LEA, and synthetic frame execution; Debug/Release synthetic tests pass.
- VideoOut presentation of CPU-written guest buffers, registered in the default runtime and covered by handler and guest-machine-code tests.
- Production recompiler integration: `LayraRuntime` now defaults to `AsmJitRecompiler_x64` for guest initializers, dependency initializers, process entry and HLE transitions; native execution is an explicit `CpuBackendKind::DirectExecution` diagnostic selection with no implicit fallback. The instruction set covers 8/16/32/64-bit MOV/MOVZX/MOVSX/ALU/shift/IMUL/SETcc/Jcc, LEA/LEAVE/CDQE/CQO, checked guest memory and UD2 traps; LOCK and unlisted forms fail explicitly.
- `LayraPS5RecompilerGuestIntegrationTests` runs a loader-produced synthetic ELF end to end through the production loader (JUMP_SLOT relocations into loader-generated import stubs), HLE registry and recompiler, verifies guest-visible results and clean termination plus unresolved-import, checked-memory-fault and LOCK-rejection negatives, and confirms explicit native selection still works.
- `runtime_guest_tls_continuity` (three modules, 100 iterations plus context-replacement negative control) now passes through the recompiler.
- SSE/SSE2 scalar and packed execution with XMM state: 128-bit MOVAPS/MOVUPS/MOVDQA/MOVDQU, MOVD/MOVQ, MOVSS/MOVSD, ADD/SUB/MUL/DIV in ps/pd/ss/sd forms, logic (xorps/andps/orps/andnps/pand/por/pxor), COMISS/COMISD/UCOMISS/UCOMISD flag semantics, CVTSI2SS/CVTSI2SD/CVTTSS2SI/CVTTSD2SI/CVTSS2SD/CVTSD2SS/CVTDQ2PS/CVTTPS2DQ, PADDB/W/D/Q, PSUBB/W/D/Q, and LDMXCSR/STMXCSR with guest rounding applied under masked host exceptions. 16-byte accesses are checked and never exposed to host page faults.
- CMOVcc, one-operand MUL/IMUL (8/16/32/64-bit, including RDX:RAX high halves), and checked DIV/IDIV at all four widths with guest divide-error reporting.
- Guest memory faults are unified: both CPU backends complete with `ORBIS_GEN2_ERROR_MEMORY_FAULT` and a `GuestException` exit reason. The runtime preserves the specific checked-access diagnostic instead of downgrading it to a host failure; initializer faults remain `InitializerFailure`.
- The HLE ABI, VideoOut guest, and cancellation suites now dispatch through the production recompiler (`AsmJitRecompiler_x64`) rather than the native diagnostic engine.
- `GuestFileSystem` implements a mount-rooted, sandboxed guest filesystem (open/read/write/seek/close, fstat/stat, mkdir, unlink, rename, access) with real metadata and errno reporting. Drive letters, UNC prefixes, `..` components and paths canonicalizing outside the mount are rejected, as are reparse-point components; Windows handles are re-checked with `GetFinalPathNameByHandleW`. `LayraRuntime` owns the filesystem, accepts a complete mount table, closes descriptors on completion, and registers the seven reviewed SharpEmu-sourced NIDs (`open`, `close`, `stat`, `fstat`, `read`, `lseek`, `write`) with the guest errno slot at `fsBase + 0x40`. `LayraPS5GuestFsRuntimeTests` executes a synthetic ELF through the loader, recompiler, HLE exports, a read-only `/app0` mount and a writable `/savedata0` mount; it verifies read, seek, fstat, stat, write, close and guest `fs:0x40` errno.
- First genuine guest graphics slice: production AGC type-3 packet decoding (NOP, SetContextRegister, SetShaderRegister, DrawIndexAuto, DispatchDirect, EventWriteEndOfPipe, IndirectBuffer, with recursion/truncation diagnostics), a bounded GFX10 decoder/IR for SOPP/EXP/VOP1/VOP2/VOPC/VOP3 forms, direct SPIR-V generation, Vulkan instance/device/offscreen/pipeline setup, and guest-memory readback. `LayraPS5GpuGuestTriangleTests` renders a 64x64 RGBA8 target from guest command words and guest shaders at `0x110000`/`0x111000`, then verifies center `(191,64,127,255)` and a clear corner. No host shader or prebuilt triangle is used. This is a narrow first slice, not GNM or game compatibility.
- Runtime-integrated guest graphics path: `GraphicsService` is owned by `LayraRuntime` and owns one lazy Vulkan context plus an extent-bound target/pipeline cache. It snapshots submitted command buffers through checked guest memory, validates ranges/alignment/extents/formats/overflow through one shared `GpuExecutor::ValidateGraphicsCommand`, parses multiple buffers into one register state, serializes submissions, uses bounded fence polling, and faults on every failure that leaves queue state uncertain and on any reported device loss. Readback returns typed cancellation/timeout/device-loss/Vulkan-error status plus explicit queue-unsafe state; uncertain queue resources survive until a device-idle shutdown. A test-only synthetic HLE export (`libLayraTest!layraTestGnmSubmitCommandBuffers`, NID `LayraTestGnm`, Gen5) carries guest AGC buffers through the real ModuleManager; no retail GNM NID is registered. The resulting checked readback is registered through verified `libSceVideoOut` NIDs, flipped and published as an immutable `FrameSnapshot` with `WaitForFrame`. `LayraPS5GraphicsE2ETests` verifies two repeated launch/render/teardown cycles, center `(191,64,127,255)`, clear corner, equality with the guest target, counter/byte behavior, a 32x32-to-64x64 target recreation both across launches and through direct same-run `Submit` calls (plus two concurrent `Submit` calls), a deterministic test-only queue-unsafe readback injection, HLE count-0/zero-size rejection, a two-buffer submission, a two-flip sequence, same-run prior-frame preservation after a failed submission/flip, six malformed/unmapped negative cases, pre-set cancellation and idempotent shutdown. Artifact: `build-audit/artifacts/guest_frame_e2e.png`; Vulkan validation was enabled and the device was an NVIDIA GeForce RTX 5070. Still synthetic evidence, not retail compatibility.
- CPU increment: BSF/BSR, BT/BTS/BTR/BTC, POPCNT/LZCNT/TZCNT, MOVS/STOS with REP/DF, 8/16/32/64-bit MUL/IMUL/DIV/IDIV, and a bounded SSE3/SSSE3/SSE4.1 subset (MOVDDUP, LDDQU, PSHUFB, PMULLD, PMINSD/PMAXSD, PTEST, ROUNDPS/ROUNDSS), with checked memory, cancellation and explicit rejection for everything outside the tested list.
- AVX/AVX2 slice: VEX.128/VEX.256 moves, packed/scalar ALU, integer operations, `VPSHUFD`, `VBROADCASTSS`, `VZEROUPPER`/`VZEROALL`, 256-bit YMM state, VEX upper-lane zeroing and host AVX/AVX2 gating; `Recompiler_avx` passes.
- Guest-thread foundation: runtime-owned scheduler with per-thread guest stacks, TLS contexts and recompiler backends; verified pthread create/join/exit/self/equal/yield NIDs and host-backed mutex/condvar/semaphore/event-flag services. `Recompiler_threading` runs four concurrent workers through a mutex-protected counter and joins them. The test drives the scheduler directly, not a guest pthread import, and the synchronization objects do not use the retail guest layout.
- Indexed drawing: `DrawIndex2`/`DrawIndexOffset2` plus index base/type/size and instance packets, 8-bit index expansion, 16/32-bit host index buffers and `vkCmdDrawIndexed`; decoded guest viewport/scissor pipeline state. `LayraPS5GpuGuestTriangleTests` passes both indexed and non-indexed guest triangles with the verified center pixel, plus the Cycle 3 viewport/scissor clipping fixture.
- Debug and Release full suites: the current runs pass 69/69 sequentially in each configuration (68 Cycle 5 cases plus `LayraPS5GameLibraryTests`), including the integrated guest acceptance, audio/pad, sync-cancellation and graphics E2E cases. The standalone GPU acceptance binary passed twenty cases with Vulkan validation in both configurations on an NVIDIA GeForce RTX 5070. An independent audit observed the pre-existing `LayraPS5LoaderTests` native-FS case fail at iteration 0 on two fresh full-suite runs before passing standalone and on rerun; 40 additional loader repetitions (20 per configuration) passed here. That native-backend flake is not graphics acceptance evidence. A fixed-address `VirtualAlloc` collision in the recompiler fixtures under parallel ASLR was reproduced and the fixture address moved out of the low 4 GiB region; the native direct-execution diagnostic suite remains timing-sensitive under parallel load and is not used as production evidence.

- Headless diagnostic foundation: `LayraPS5.exe --diagnose` now produces a bounded, versioned JSONL trace and final summary without changing the no-argument GUI or single-path launch behavior. Loader/module/import facts, lifecycle stages, CPU entry/fault results, HLE observations, GPU first-error/target stats, VideoOut flips and the final outcome are recorded. `--stop-after load|init|entry|run` provides intentional boundaries; a wall-clock deadline requests cooperative stop, flushes the partial trace and returns 124. `LayraPS5DiagnosticsTests` covers schema/partial flush, lifecycle stages, stop-after, unresolved NID, guest UD2, GPU rejection and a real timeout subprocess. Commercial execution is still blocked on an owner-supplied decrypted `eboot.bin` plus content root; encrypted SELF and PKG/PFS decryption remain out of scope.

## Cycle 3 verified slices

- AGC state is decoded into an additive `AgcState`; absent registers preserve the earlier full-target,
  one-triangle behavior. Guest vertex fetch reads V# buffer and attribute tables (8 buffers/16 attributes,
  named formats, per-instance records), and the executor uses guest viewport, scissor, color mask, depth,
  stencil and blend state with `vkCmdDraw`/`vkCmdDrawIndexed`.
- Depth/stencil/blend acceptance covers a near quad winning over a farther quad in both submission orders,
  stencil EQUAL accept/reject (full-screen quad, not a half-screen region), exact 50% alpha bytes, and
  write-mask preservation. Combined depth/stencil targets use D32S8 for Z32 depth; a direct regression asserts
  that selection, and depth writeback with a combined target is rejected by name rather than written incorrectly. Stencil operations/both faces and negative
  unsupported blend/compare/format cases are not yet tested.
- Textures/samplers: T#/S# decode, RGBA8/R8 UNORM, linear plus Standard4KB/64KB 32-bpp detile (built from
  documented formulas, no copied tables), per-submission upload and combined image samplers with
  `IMAGE_SAMPLE`. At the Cycle 3 boundary BGRA8 textures and a descriptor-keyed upload cache were not implemented;
  Cycle 4 now covers them. The guest scene renders a 128x128 RGBA8 + D32 target and saves
  `build-audit/artifacts/guest_scene_e2e.png`; seventeen GPU cases pass with `LAYRA_VK_VALIDATION=1` after Cycle 4.
- Audio/input: runtime-owned `AudioOutService` and `PadService` with eleven verified NIDs registered in
  `CreateDefault`; six-argument audio open, exact S16/F32 conversion, ScePadData layout, deadzone, vibration,
  optional GUI SDL3 audio sink, and HLE-level acceptance with capture/synthetic sources.
- Threads: HLE mutex/condvar/semaphore/event-flag waits are cancellation-aware, join is bounded, and the
  scheduler uses a separate shutdown token so teardown cannot poison later runs. `LayraPS5SyncWaitCancellationTests`
  covers cancellation of all four wait kinds.
- Debug and Release full suites each pass 68/68 sequentially; the GPU acceptance binary passes twenty cases with
  Vulkan validation enabled.

**Not implemented in Cycle 3:** generic AMD64 Variant II DTV/lazy TLS blocks, the loader-produced guest pthread
ELF test, guest CPUID leaves, LOCK/CMPXCHG/XADD atomics, added SSE compare/convert/pack/shuffle forms beyond the
existing subset, REP SCAS/CMPS, x87, full AVX2, guest exception delivery and concurrent code-cache invalidation.
At that Cycle 3 boundary the host gamepad was not fed into `PadService` by the GUI, and no retail content was executed. Cycle 5's SDL3 path now does feed it (see above).

## Cycle 8 verified slices

- Diagnostics: `GuestAddressMap`, `IExecutionObserver`/`ExecutionRecorder`, and a bounded Zydis xref scanner. New flags `--xref`, `--watch-read`, `--watch-write`, `--watch-range`, `--stop-on-unresolved-required`, `--watch-limit`, `--xref-limit` and `--progress-interval-seconds`; module-relative specs and relocation metadata. Watch hits carry old/new bytes, RIP/module offset, thread, registers and recent HLE calls; HLE calls snapshot watched ranges before/after. Progress reports instructions/blocks/unique counts/rate/HLE/threads/sync/GPU/frames/stall/loop candidates; loops are never skipped. See [DIAGNOSTICS.md](DIAGNOSTICS.md).
- Tests: `LayraPS5DiagnosticsTests` runs real recompiled guest fixtures for watched write/read old/new values, a module-relative `:SIZE` range, RIP/thread/register fields, xref hit fields, control-run RAX equality, a spin fixture that reaches its deadline, loop candidate reporting, a required unresolved-import stop (weak imports are not separately fixtured), clean-return thread counts and parser bounds. `RunDiagnosticSession` now returns after explicit teardown, so all cases in one process execute.
- Compatibility: `vsprintf_s` (`+qitMEbkSWk`) reads a guest SysV va_list, enforces destination size and returns `-1` with a zeroed first byte when truncation would occur; VEX `VPACKUSWB`/`VPACKSSWB`/`VPACKUSDW`/`VPACKSSDW` decode through the existing pack helper; `sceKernelReleaseDirectMemory`, `sceKernelCheckedReleaseDirectMemory`, `sceKernelMunmap`/`munmap` are registered with real allocation tracking; ctype accessor logs are hexadecimal. `LayraPS5HleLibcInternalTests` covers va_list formatting/truncation, pack saturation, release and double-release.
- Commercial evidence (Release unless stated): Atlas Fallen (PPSA03390) executes 5,248,923 instructions/722,439 blocks for 60 s with 16,076 HLE calls, no GPU submission and no watch hit on `0x80505DF68`; last RIP `eboot.bin+0x325b312`, top block `0x803d56cc0`, top HLE `_Mtx_lock`/`_Mtx_unlock` (3,902 each). Debug reproduced the same no-hit result at 3,996,888 instructions. PPSA03130 logs `_Getptolower -> 0x6fff00000c82` and then fails genuinely at `0x801e9e871` with `rdi=0x1fdff27b80`, `r15=0x1d4c00000000`, wild address `0x1d6bdff27b82`. PPSA05366 runs 2,050,121 instructions and loops on direct-memory allocation/get-size with guest commit failures (Win32 `0x5AF`). PPSA07426 Release reproduces the null global `0x807e55f88` and faults at `0x800f6931c` with RDI=0. Wukong (`PPSA23226`) spends its 45 s window in a 46.5 MB relocation scan and ends in `ShutdownTimeout`; no entry claim.
- Verification: Debug and Release full CTest each pass 70/70; four GPU/Vulkan suites pass with `LAYRA_VK_VALIDATION=1`. The xref scan is hard-bounded to 2 s/64 MiB/4 M instructions and reports `truncated=true`; a truncated scan is not evidence of absence.

## Cycle 17 verified slices

- CPU: VEX/SSE gaps `vpmovmskb`, `vcvtpd2ps` (legacy, VEX.128 and VEX.256 with XMM destination) and `vpminud` (legacy/VEX register and memory) are decoded, translated and executed. `Recompiler_vex_gaps` covers sign bits, NaN, negative zero and unsigned `0xFFFFFFFF` versus 0; `RecompilerTests` cases `vex_gaps`, `cvtps2pd`, `avx`, `avx2`, `sse_ext` and `simd` pass in Release.
- HLE: `sceKernelGetModuleInfo` (`kUpgrXIrz7Q`), `sceKernelGetModuleList` (`IuxnUuXk6Bg`), `sceKernelMprotect` (`vSMAm3cxYTY`) and `sceKernelDebugOutText` (`9JYNqN6jAKI`) are registered (469 default exports) and covered by HLE group `kernel-module`. `sceKernelDlsym` now resolves libkernel names for handles `0x2001`/`0x1` to guest-callable dynamic HLE trampolines at `0x720000000000` for registered exports; misses still return `0x80020003` with no fake pointer. `LayraPS5HleTests dlsym` and `LayraPS5LoaderTests --dlsym` pass.
- Deferred: the PPSA16527 `rdx=0` origin cannot be attributed from the current log because its segment has no HLE dispatch trace; the owner rerun with tracing is pending. SharpEmu reference refreshed to `0d1edf0` (2026-12-27); nightly workflow summary is in [SHARPEMU_REFERENCE.md](SHARPEMU_REFERENCE.md). No retail instruction-stream or playability claim follows.

## Cycle 11 verified slices

- Startup parity: the runtime runs dependency `DT_INIT`/init arrays in dependency order and the main image `DT_PREINIT_ARRAY`, but defers the main image `DT_INIT`/init array to the guest CRT entry, matching SharpEmu. The main module is marked initialized only after entry returns successfully (`ORBIS_GEN2_OK`); a faulting entry leaves it uninitialized. Synthetic fixtures now model a guest `_start` that calls the main initializer exactly once; the TLS negative control traps before the main HLE transition when its context is replaced.
- CPU gaps found by commercial traces: the CMOVLE/Greater condition emitter now masks `SF^OF` to one bit (the IF bit previously made every signed LE/Greater test true); `VMOVSHDUP`/`VMOVSLDUP`, `BLSI`/`BLSR`/`BLSMSK`, high-byte registers (`AH`/`BH`/`CH`/`DH`) across MOV, ALU, unary, shift and SETcc forms, `INT 0x41` as a guest trap, `RDTSC` and scalar-double VEX forms (`VDIVSD` and the other `*SD` mnemonics) are implemented with exact-byte tests. `INT 0x41` is not ignored.
- Diagnostics: `--reloc <module+0xOFFSET[:SIZE]|module+0xSTART-0xEND>` is a bounded, read-only relocation filter with target/module/type/NID/addend/value logging and a match count; `--trace-reg <module+0xOFFSET:COUNT>` forces one-instruction blocks in a bounded window and records post-instruction GPR/RFLAGS plus instruction text (count capped at 100000). Loader search paths now include `sce_modules` and `Media/Modules`. Phase events report `load`, `init` and `entry` elapsed milliseconds.
- Commercial evidence (Release, bounded runs): PPSA03130 executes 2,115,518 instructions in 382,387 blocks at about 1.09M/s with 10,229 HLE calls and reaches `0x80128db56`, a guest `ud2` after `call 0x80231B1C0`; the preceding `int 0x41` at `0x80128db4a` is skipped. This is 5.8x the Cycle 10 instruction count and past the former `VMOVSHDUP`, `BLSI`, `movzx edi,ch`, `int 0x41` and `VDIVSD`/`RDTSC` gaps. PPSA05366 executes 9,763,544 instructions in 1,811,835 blocks at about 0.99M/s with 318,855 HLE calls and faults on a 32-bit read of `0xb6f8c3e400` inside the 6 GiB reservation (`0xb600130000+0x17fed0000`, protection 0); this is 3.9x the Cycle 10 count. Atlas Fallen (PPSA03390) executes 5,388,978 instructions in 887,990 blocks at about 1.57M/s with 48,766 HLE calls and faults at `0x80024b037` on `[0x80505DF68]=0`. A transient wild write to `0xffffffff80020001` at `0x80111d63d` disappeared after high-byte ALU/unary/SETcc writes were corrected, so that write was an emulator defect, not a second title bug. PPSA07426 executes 23,756 instructions and still faults at `0x800f6931c` on `[0x807e55f88]=0`. PPSA23226 executes 26,899 instructions and still faults at `0x802a979e9` on `[0x81fc52408]=0`. All five report zero GPU submissions and zero frames; no title reaches menus or gameplay.
- Verification: 74/74 CTest cases pass in Debug and Release; the four Vulkan suites pass with `LAYRA_VK_VALIDATION=1` in both configurations. The remaining Cycle 11 gaps are adjacent-module preload, late data-symbol rebinding, bounded module handles/`StartAtBoot`, `sceKernelLoadStartModule`, loader cancellation/rollback tests, CLI tests for `--reloc`/`--trace-reg`, relocation/TLS/HLE phase counters, memory invariant/stress tests, the three null-global root causes and the PPSA05366 mapping history. No commit or push was made.

## Cycle 10 verified slices

- CPU insert/extract and shuffle family: `VINSERTPS`/`VEXTRACTPS` are decoded through one form check with exact 4-byte memory sources, correct `imm8[7:6]`/`imm8[5:4]`/zero-mask semantics and VEX.128 upper-lane zeroing. Packed `VRCpps`/`VRSQRTPS` use their two-operand VEX forms; `VCMPPS`/`VCMPPD` and scalar `VCMPSD` reuse the tested compare lane-mask path; `SHUFPS`/`SHUFPD`/`VSHUFPS`/`VSHUFPD` select lanes with the architectural immediate layout, including the high-lane `imm8[2:3]` bits of 256-bit `VSHUFPD`; `VINSERTPS` keeps the VEX.L=1 rejection. `Recompiler_avx` and `Recompiler_sse_ext` cover the exact dump bytes `c4 e3 71 21 c0 10` and `c5 f9 c6 c8 01`, plus register/memory sources, both lane fields, zero masks, aliasing, upper-YMM zeroing, unmapped sources and invalid encodings.
- HLE/direct memory: `sceKernelVirtualQuery` (`rVjRvHJ0X6c`) returns a 72-byte Gen5 descriptor with region, direct offset/type, protection and state. `sceKernelReleaseDirectMemory` leaves existing virtual views readable until `sceKernelMunmap` while clearing direct-allocation tracking; fixed maps replace overlaps unless `NO_OVERWRITE` (`0x80`) is set, in which case they fail with ENOMEM over any non-free range, including reservations. The libc++ guard protocol writes pending `0x100` during construction and complete `1` on release, so constructors are not skipped. These behaviors have HLE tests and SharpEmu cross-checks.
- Commercial evidence (Release, bounded runs): PPSA05366 executes 2,506,003 instructions in 402,143 blocks at about 2.5M/s with 24,093 HLE calls; `VINSERTPS`/`VRCpps`/`VCMPPS` pass and the next fault is a genuine 32-bit read of uncommitted reserved page `0xb62461e490` inside the 6 GiB reservation. PPSA03390 (Atlas Fallen) executes 37,212,671 instructions in 6,157,258 blocks at about 8.2M/s with 94,729 HLE calls and faults at `0x80024b037` on `[0x80505DF68]=0`; a bounded relocation watch reports zero target relocations. PPSA07426 executes 23,606 instructions, then faults at `0x800f6931c` on `[0x807e55f88]=0`; relocation watches for `0x807e55f88` and the `0x807DD7788` singleton chain report zero matches. PPSA23226 executes 26,755 instructions and faults at `0x802a979e9` on `[0x81fc52408]=0`; relocation and write watches report no writer, and the value originates from the never-written BSS global `0x81fbf1578` returned by `0x8029d5c50`. PPSA03130 executes 362,887 instructions and still faults on the wild write at `0x801e9e871`. No title submits GPU work, flips a frame, reaches menus or reaches gameplay; these are bounded observations, not compatibility claims.
- Diagnostics: a bounded, read-only `LAYRA_RELOC_WATCH=<start>-<end>` developer watch logs matching relocation target/type/NID/addend/value/module and a match count. `--reloc`, relocation-loop cancellation inside the loader and `--trace-reg` are not implemented; the remaining blockers are recorded as gaps rather than patched around.
- Verification: 71/71 CTest cases pass in Debug and Release; the four Vulkan suites (`LayraPS5GcnShaderTests`, `LayraPS5GpuGuestTriangleTests`, `LayraPS5VulkanSmokeTests`, `LayraPS5GraphicsE2ETests`) pass with `LAYRA_VK_VALIDATION=1` in both configurations. Two sequential independent audits reviewed the Cycle 9 carry-over items and the new changes; confirmed findings (256-bit `VSHUFPD` selectors, dropped Map2 memory type, lost vector fault addresses, pending/abort guard races and hexadecimal relocation logging) were fixed and the affected tests rerun. No commit or push was made.

## Cycle 9 verified slices

- Guest memory fast path: `NativeVirtualMemory` now tracks reserved/committed state and protection in its own interval map. Checked reads/writes no longer call `VirtualQuery`; a read-only write, a reserved access and an unmapped access fail without host page faults. `Reserve()` records sparse guest ranges without host commit, image loading uses it for the 23.9 GiB Wukong span, and `Map()` commits only the mapped subrange and rolls back on failure. New `Recompiler_guest_memory` covers read-only writes, reserved accesses, map-in-reservation, a 1 GiB low-commit reservation, direct aliases, unmap/reuse and protection changes.
- Reference direct-memory model: 16 GiB direct plus 448 MiB flexible memory, 16 KiB pages, a free-range allocator with alignment/search bounds/type/rollback/reuse, and a lazily committed shared backing store. Direct aliases share bytes; sequential mappings merge so a checked write can cross an old 16 KiB boundary. `sceKernelMapDirectMemory2` now decodes the distinct 7-argument ABI (alignment at `[rsp+8]`), `sceKernelReserveVirtualRange` selects a free guest range for non-fixed requests and never falls back to a 236 GiB eager commit, and both `AvailableDirectMemorySize` forms plus configured/available flexible queries are registered. PPSA05366 no longer fails with Win32 `0x5AF`; its allocator completes 6,145 allocations and the run executes 18,731,559 instructions in 1.4 s (13.27M/s progress-only) before the next unsupported CPU form, `VINSERTPS` at `0x8016c6844` (the 30 s cap was not reached). The former `0xb600070000` initializer read no longer faults.
- CPU coverage added during Cycle 9 verification: register-source `VBROADCASTSS` (AVX2), `VPBLENDW` and scalar `VCMPSS` with lane-mask/merge semantics. `Recompiler_avx` covers all three forms; the next rejected form is `VINSERTPS`.
- Recompiler overhead: one checked 15-byte fetch per translated instruction instead of up to 15 one-byte reads, a thread-local Zydis decoder, stack-based block verification with no per-hit vector allocation, lock-free hit/execution/verified-byte counters, an import-stub aperture test that skips two hash lookups on normal blocks, and `CpuContext` synchronization only at HLE/fault/observer/exit. Atlas Fallen measured 5,789,097 instructions/s with the full observer and 7,289,334 instructions/s with `--observe progress`, up from 87,186/s in Cycle 8. No native fallback or unchecked execution was added.
- Loader: rela/sym/str tables are read in bulk, symbols and strings are cached by index, import stubs are indexed by NID, unresolved warnings are deduplicated with a per-library/NID count summary, and the 1,958,297-entry Wukong relocation table now collects and applies in a sub-second load. `PPSA23226` passes `--stop-after load` in about 0.65 s instead of stalling past 45 s.
- Diagnostics: `--observe full|progress|none`, bounded read-only `--disasm <spec> --disasm-count N`, and opt-in `LAYRA_HLE_TRACE=1` call tracing were added. `--trace-reg` is not implemented; the remaining register-provenance question is recorded as an explicit gap.
- Commercial evidence (Release, Cycle 9): Atlas Fallen reaches the former latent BSS global `0x80505DF68` at `0x80024b037` after 37,212,671 instructions in 5.7 s (previously 60 s without reaching it); all 1,965 static xrefs are reads and no write watch fires, so the writer is still missing. Wukong loads. PPSA03130 still faults at the same wild write `0x801e9e871` (`r15=0x1d4c00000000`). PPSA07426 now completes its direct-memory initialization and reaches the known zero libc++ global `0x807e55f88` at `0x800f6931c`; the disassembly shows a static accessor whose guard is set but whose singleton pointer chain (`0x807DD7788`) is zero. PPSA05366 gets past the former `0xb600070000` initializer read and executes 18,731,559 instructions in 1.4 s (13.27M/s progress-only); it then stops on an explicitly rejected `VINSERTPS` at `0x8016c6844`. No title reaches menus or gameplay.
- Verification: 71/71 CTest cases pass in Debug and Release, including the new `Recompiler_guest_memory`; the four Vulkan suites pass with `LAYRA_VK_VALIDATION=1` in both configurations. No commit or push was made.

## Cycle 7 verified slices

- HLE: guest-resident 257-entry C-locale ctype tables and `_Getpctype`/`_Getptolower`/`_Getptoupper` under computed NIDs; `sprintf`, `strcspn`, `time`, `srand`, C11 condition/thread functions, `__cxa_thread_atexit`, `sceKernelDlsym`, pthread-create/setprio aliases, and direct-memory services with real guest mappings. `LayraPS5HleLibcInternalTests` passes, including a full 256-byte case-table cross-check and formatted output.
- CPU: FMA3 132/213/231 in SS/SD/PS/PD forms, `VRSQRTSS`/`VRCPSS`, packed immediate shifts, VEX `VCVTDQ2PS`/`VCVTTPS2DQ`/`VCVTPS2DQ`, and BMI1 `BEXTR`, all covered by `Recompiler_avx`, `Recompiler_avx2` and `Recompiler_arithmetic`.
- Shutdown: the guest-thread scheduler requests cancellation, waits a fixed grace bound, records live worker state/RIP and detaches rather than terminating a host thread. Windows reservations are tracked as ranges instead of one entry per 64 KiB granule; the diagnostic harness closes its trace and exits without running process-wide destructors that can spend minutes releasing a failed large mapping. A 20 s PPSA05366 run exits on its normal deadline in 21 s with no `ShutdownTimeout`.
- Commercial evidence: Atlas Fallen (PPSA03390) runs 60 s with no `0x80505DF68` fault and no GPU submission; PPSA03130 receives a valid guest ctype pointer and next faults at the wild write `0x801e9e871`; PPSA07426 reads the zero-filled `0x807e55f88` and faults on the null result; PPSA23226 reaches its 25 s deadline; PPSA05366 exits on its bounded deadline with no `ShutdownTimeout`; an earlier initializer run reached `vpackuswb` and exited 1. No title reaches menus, rendering or gameplay.
- Debug and Release full CTest each pass 70/70; the four GPU/Vulkan suites pass with `LAYRA_VK_VALIDATION=1`.

## Cycle 6 verified slices

- CPU: `VPERMQ` now reads one 256-bit source plus the imm8 selector; selector tests cover `0x1B`, `0x00`, `0xE4`, `0xFF`, in-place and memory sources. The VEX `VPEXTRB/W/D/Q` and `VPINSRB/W/D/Q` forms are decoded, with `VPEXTRQ` register and memory tests. MUL/IMUL memory sources, VEX ALU memory sources and aligned vector stores now follow the helper-liveness rule (checked helpers may clobber RAX/RCX/RDX/R8-R11/XMM0-XMM5); all 33 `Recompiler_*` cases pass in Debug and Release.
- Loader/data symbols: `JUMP_SLOT` imports stay callable stubs, while `GLOB_DAT`/`64` and non-`JUMP_SLOT` `STT_OBJECT` imports bind to stable guest data; `32`/`32S` narrow relocations are rejected when the target is out of range. The locale vtable slots 0/1 point to guest-resident incref/decref code; `LayraPS5HleTests data-symbols` verifies refcount 1→2→1→0, a second-thread TCB canary and reload lifetime. Imported-data-symbol loader tests cover known/unknown objects, function imports, narrow relocations and C++ ABI objects.
- Commercial: Atlas Fallen (PPSA03390) passes `DT_INIT`, reaches process entry and runs 56 s of guest code before loading the null guest global `0x80505DF68` at `0x80024b029` and dereferencing it at `0x80024b037`. PPSA03130 reaches its `libSceNpEntitlementAccess.sprx` initializer and stops on unresolved export `1uJgoVq3bQU`; PPSA07426 and PPSA23226 stop in `DT_INIT` on null guest globals; PPSA05366 reaches a bounded shutdown timeout. No title reaches menus or gameplay.
- Vulkan: `UploadTexture` now uses a bounded, cancellation-aware 30 s fence poll, classifies device loss, cancellation and timeout, checks `vkBeginCommandBuffer`/`vkEndCommandBuffer`, and defers the fence, command buffer and staging buffer together after a failed submit or wait. `CreateTexture` is transactional, and a queue-unsafe upload defers the texture handles instead of destroying an image the queue may still use. The four Vulkan suites pass with `LAYRA_VK_VALIDATION=1`.
- Verification: Debug and Release full CTest each pass 69/69; the standalone GPU acceptance binary passes 20 cases with validation on the NVIDIA GeForce RTX 5070. Traces are under `build-audit/diagnostics/cycle6/`.
- Remaining blockers: the null guest globals in PPSA03390/PPSA07426/PPSA23226 need the owning initializer or HLE service; PPSA03130 needs the `libSceNpEntitlementAccess` export `1uJgoVq3bQU` with correct semantics; PPSA05366 needs the shutdown path bounded. No retail compatibility or playability claim follows.

## Cycle 5 verified slices

- Graphics resources: AGC V# descriptors are decoded strictly for shader-visible constants and storage buffers. The
  graphics path loads a fixed `uvec4[4096]` UBO view through `S_LOAD_DWORDX4`; the compute path exposes one
  storage-buffer V# at compute user-data SGPR 0 and storage binding 0. Unsupported descriptor fields, unmapped
  ranges and over-wide accesses are named rejections rather than approximations.
- Compute: the guest encodes a GFX10 compute shader with `BUFFER_STORE_DWORD`; a `DispatchDirect` packet supplies
  its dimensions and user data. The translator emits direct SPIR-V with local size 1,1,1, the executor creates a
  storage buffer/pipeline/descriptor set, dispatches, barriers and reads back the storage buffer into guest memory.
  `LayraPS5GpuGuestTriangleTests` verifies four exact float results, service routing, partial writeback and a
  graphics draw that consumes the compute output as a UBO; `LayraPS5GraphicsE2ETests` additionally drives compute
  and the consuming graphics submission through the loader/recompiler/HLE path. Artifact:
  `build-audit/artifacts/guest_compute_graphics.png`. Compute without a storage-buffer V# or with invalid dispatch
  dimensions is rejected by name; this is one fixed binding, not full compute ABI.
- MRT: `CB_COLOR0`..`CB_COLOR7` use the GFX10 per-target register stride, and up to eight color attachments are
  accepted. `OffscreenTarget::CreateMrt` owns per-attachment images/views/render passes and exact per-target
  readback/clear; pipeline state carries the attachment count and per-target write masks. The two-target fixture
  exports COLOR0 red and COLOR1 green and passes under `LAYRA_VK_VALIDATION=1`. Blending with multiple targets is
  explicitly rejected because the blending model is single-target.
- CPU state/exception correctness: CPUID/XSAVE/FXSAVE state was audited and the exception path now records the
  exact faulting guest RIP and checked address, preserves GPR/RFLAGS/SIMD/RSP/TLS context, and retries at that RIP
  instead of restarting the thread entry. A new regression proves a store executed before the fault is not
  replayed. The checked-helper bool test now uses `AL`, fixing a latent ABI bug where undefined upper `EAX` bits
  could continue a block after a fault.
- Audio/input and demo: `AudioOutService` and `PadService` remain runtime-owned; the GUI pumps the paced audio ring
  into an optional SDL3 `SDL_AudioStream`, polls an SDL3 gamepad into `PadService`, and maps vibration to
  `SDL_RumbleGamepad`. The integrated guest acceptance exercises guest PCM and synthetic pad bytes through the real
  loader/recompiler/HLE path. `LayraPS5AudioPadTests` is synthetic service/HLE evidence; physical controller and
  speaker verification is an owner manual procedure, not claimed here. The PS5-inspired shell's game pane renders
  the genuine guest frame; no host animation or parallel renderer is used.
- Compatibility schema: the target list now has 25 reserved slots. Only the 14 currently named targets are
  asserted as first-wave priorities; the remaining 11 slots are intentionally unnamed and must not be inferred or
  invented. Everything remains unverified against retail content.

**Cycle 5 boundary:** the compute ABI is one storage-buffer binding with fixed local size; MRT is limited to color
attachments with no multi-target blending; the UBO is a fixed-size view; direct/vblank presentation, full GNM and
retail shaders remain unimplemented. No commercial `eboot.bin` reached entry or playability; five decrypted dumps
were executed through load/initializer diagnostics (see the commercial section below). No playability or
retail-compatibility claim follows.

## Commercial compatibility diagnostics (continuation)

- Five owner-supplied decrypted dumps load completely after the SCE dependency/NID, decrypted-overlay,
  module-alias, duplicate-export and shared-page protection fixes. Game discovery now identifies installations by
  their metadata root and classifies nested `decrypted`/`base_game` executables as support, not additional games.
- All five then stop in a guest `UD2` during an initializer: `libSceNpCppWebApi.prx` for PPSA23226/PPSA05366/
  PPSA07426, `libSceNpEntitlementAccess.sprx` for PPSA03130, and `eboot.bin` for PPSA03390. The NP/HTTP/JSON/RTC
  dependencies are left to HLE without satisfying exports, so the guest aborts. The next compatibility gate is
  implementing those services (or their explicit failure semantics) and adding a register/stack snapshot on the
  `UD2` trap so the abort path can be tied to the originating import.
- Evidence: `build-audit/diagnostics/PPSA*-init*.jsonl`; current Debug/Release suites 69/69 and 20 Vulkan acceptance
  cases with validation on the RTX 5070.

## Cycle 4 verified slices

- CPU: guest CPUID leaves `0`, `1`, `4`, `7`, `0x80000000`-`0x80000008` and `0xD` advertise the implemented
  instruction families; x87/MMX/FMA/AES/AVX-512 stay clear, AVX/AVX2 remain host-gated, and unlisted encodings
  remain explicit rejections. XGETBV/XSETBV/XSAVE/XRSTOR and FXSAVE/FXRSTOR are advertised only for the tested
  XCR0 subset; XSAVE transfers 576 bytes with an x87-only XCR0 and 832 bytes when AVX is enabled, and XRSTOR
  rejects a state mask outside XCR0. LOCK ADD/SUB/AND/OR/XOR/INC/DEC/NEG/NOT, CMPXCHG/CMPXCHG8B/CMPXCHG16B,
  XADD/XCHG, fences and PAUSE are translated with checked guest ranges and a striped-lock fallback for unaligned
  operands. `Recompiler_cpuid` covers the state-area size, round-trip and negative forms; `Recompiler_atomics`
  covers CMPXCHG16B success/failure/alignment, SETcc and fences/PAUSE. REP/REPE/REPNE SCAS/CMPS complete the
  string matrix with exact RCX/RSI/RDI and cancellation. `Recompiler_cpuid`, `Recompiler_atomics`,
  `Recompiler_strings_compare` and the extended `Recompiler_muldiv` pass.
- Vector/FP: curated SSE3/SSSE3/SSE4.1 and AVX2 forms are a finite subset implemented with scalar lane helpers
  where applicable and host-gated native lowering for AVX/AVX2; unlisted encodings remain explicit rejections.
  MXCSR status is merged at block end with controls preserved; COMISS/UCOMISS NaN and invalid-operation
  semantics, rounding, FTZ and DAZ are covered by `Recompiler_sse_ext`, `Recompiler_avx2` and
  `Recompiler_mxcsr`.
- Exceptions: `sceKernelInstallExceptionHandler`, `sceKernelRemoveExceptionHandler` and
  `sceKernelRaiseException` are registered with a per-process handler table and scheduler delivery on a dedicated
  guest exception stack. `LayraPS5GuestExceptionTests` covers divide, page-fault and invalid-opcode handlers that
  repair guest memory or redirect the retried path, worker delivery, removal (including not-found removal) and an
  unhandled fault. The handler/ucontext ABI is synthetic. Cycle 5 replaces the thread-entry retry with exact fault-RIP
  recovery while keeping this synthetic handler contract.
- TLS/threads: generation-tagged DTV, late module registration, lazy aligned blocks and a bounded per-thread
  dynamic area are installed at TP+8 and resolved under lock. The loader-produced pthread ELF imports create,
  join, exit, self, mutex, cond, semaphore, event-flag and `__tls_get_addr` NIDs; it verifies worker results,
  distinct TLS contexts, synchronization and join cleanup. Runtime-stop cancellation is covered by the
  sync-wait-cancellation and loader cancellation cases. Tests:
  `LayraPS5GuestTlsTests`, `LayraPS5GuestTlsResolverTests`, `runtime_guest_tls_continuity` and
  `LayraPS5GuestThreadElfTests` (`LayraPS5LoaderTests --pthread-guest`).
- Graphics: BGRA8 textures/targets, `R32G32B32_FLOAT` attributes, separate front/back stencil, a half-screen stencil
  region, blend constants/MIN/MAX, a descriptor/content-hash texture upload cache and named format rejection are
  covered by twenty `LayraPS5GpuGuestTriangleTests` cases under `LAYRA_VK_VALIDATION=1`, including the
  bounded UBO, MRT and compute fixtures; the pre-Cycle-5 compute rejection is superseded by the named
  graphics/compute AGC separation negative.
- Acceptance: `LayraPS5IntegratedGuestTests` drives a loader-produced ELF through pthread create/join, DTV TLS,
  mutex/cond signal, `scePadRead`, guest instance-color mutation, the shared 128x128 textured/depth AGC scene,
  Vulkan, a VideoOut flip and guest PCM audio. Two synthetic pad states produce 64 and 192 grey center pixels;
  the published frame equals the guest target and is saved as
  `build-audit/artifacts/integrated_guest_frame.png`.
- Audio/input: bounded audio ring/pacing, underrun/overrun, pause/resume, sink failure and cancellation are covered
  by `LayraPS5AudioPadTests`. The GUI polls SDL3 gamepad state and maps vibration to `SDL_RumbleGamepad`; no
  physical controller or real audio device was available to verify.

**Cycle 4 boundary:** multiple render targets, shader-visible UBO/SRD binding and compute dispatch were not
implemented at that boundary; Cycle 5 adds the bounded versions above. Direct/vblank presentation and full GNM
coverage remain unimplemented. No retail content was executed, and no playability or commercial-compatibility
claim follows.

## Next milestones

Cycle 1's diagnostic foundation is complete, and the owner supplied five decrypted targets. They all pass `load`; the immediate gate is now the first initializer blocker recorded in the commercial diagnostics section, not further loader discovery. Do not infer entry, menu or gameplay progress from a successful load.

1. Add the remaining SSE3/SSSE3/SSE4 forms, SCAS/CMPS string forms, then broaden the tested instruction matrix.
2. Add x87 and LOCK/atomic semantics, then guest exception delivery.
3. Add concurrent guest-code mutation coordination before relaxing per-block byte verification.
4. Extend guest-thread validation to entry through a real guest `pthread_create` import, persistent TLS contexts, dynamic TLS blocks and scheduler-wide cancellation of blocked HLE waits. Replace the host-handle-at-guest-address synchronization shim only after the retail mutex/condvar layout is verified.
5. Broaden the gated AGC/GFX10 slice beyond the Cycle 5 bounded resources/compute/MRT work: more descriptor and resource layouts, compute local sizes and bindings, multi-target blending, synchronization/caching and retail GNM packet coverage. Require independent expected frames and AMD ISA cross-checks; the current fixtures are not a GNM implementation.
7. Build audio and input around runtime-owned guest process/thread boundaries; extend the completed diagnostic harness as those services arrive.
8. Continue the library shell: real `icon0.png` covers and `pic0.png`/`pic1.png` home art are decoded (stb_image) and drawn, and three local profiles are selectable with persisted state. Remaining: per-game detail and settings panes, switching user from the home screen, console filtering, and a runtime CPU-backend selector.
9. Rendering path: CPU buffer registration and presentation through `sceVideoOut` is verified, and the synthetic guest AGC/GFX10/Vulkan readback is now registered, flipped and published through the same VideoOut service. Direct GPU presentation, tiled/HDR buffer attributes, texture sampling and vblank/flip events remain gated follow-ons.

## Known tree gaps

- The frontend is a development shell; see the frontend section of [DEVELOPER_HANDOVER.md](DEVELOPER_HANDOVER.md) for the specific gaps. It uploads the latest VideoOut frame to a texture, and the synthetic AGC/GFX10/Vulkan readback is registered and flipped through VideoOut, so the game-screen pane can display it; no manual frontend run was performed for this milestone. Real cover art and profiles are implemented, but the new art/profile layout has not been visually reverified, and there is no per-game settings or backend-selection support.
- `src/core/loader/module_registry.cpp` is in no build target; `src/debugger`, `src/debug_client`, `src/shader_compiler`, `src/source_generators`, and `src/lib_atrac9` are empty.
- Many build directories are present. Validate in one current directory (`build-audit`) and treat the rest as historical.

## Verification gate per milestone

Use Debug and Release builds in a named non-stale directory; run focused tests followed by full CTest. Keep negative controls active in Release. Report exact unsupported operations and do not convert execution reachability into a success assertion. Run the full suite sequentially for the acceptance record; parallel CTest is a stress run and can expose the native diagnostic backend's timing sensitivity.
