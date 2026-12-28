# SharpEmu architecture reference

## Snapshot and scope

**Refresh (2026-12-19):** Both git clones (`reference code for LayraPS5/SharpEmu` and
`G:/MyProjects/References/SharpEmu`) were fetched from `https://github.com/sharpemu/sharpemu`
and moved from `ef7390c6e92062ff20ef18dd5c1421b3602d2b52` to
`3ed970618f874914e04902df89c8e83b1028edea` (2026-12-19, `main`, 44 commits). The working
trees showed only CRLF line-ending changes before the update, so `git reset --hard`
was applied to both clones. The older non-git `sharpemu-main` snapshot was left
unchanged. A new KytyPS5 reference clone is recorded in [KYTYPS5_REFERENCE.md](KYTYPS5_REFERENCE.md).

**Refresh (2026-12-28):** The in-project git clone `reference code for LayraPS5/SharpEmu` was fetched from `https://github.com/sharpemu/sharpemu` and moved to `0d1edf0fc0492b641e635425578e172fcde6fb34` (2026-12-27, `Direct vertex input (#1278)`). The separate `G:/MyProjects/References/SharpEmu` clone was not updated in this batch. Nightly build findings from the refreshed clone are in the Cycle 17 section below.

The local source is at `G:/MyProjects/reference code for LayraPS5/sharpemu-main/sharpemu-main`. It is a source snapshot without its own `.git` metadata, so the requested revision `7a25bbea349cfd57c2cbfe3c5bf0932ee38bc795` is **not verified** as the local source revision. Treat this as design study, not a pinned upstream audit. SharpEmu headers identify the project as GPL-2.0-or-later; third-party components have separate licenses in its `LICENSES` and package metadata. Do not copy code until the exact source revision and file-level notices are established.

A separate shallow clone was created at `G:/MyProjects/References/SharpEmu` on 2026-12-05. Its verified `HEAD` is `ef7390c6e92062ff20ef18dd5c1421b3602d2b52` (`master` from `https://github.com/sharpemu/sharpemu`). Use that clone when a pinned upstream revision matters; the older in-project snapshot is retained for comparison but is not revision-verified. The CPU HLE dispatch was implemented against Layra's existing `ICpuBackend`, `CpuContext`, and `HLE::ModuleManager` interfaces. For the graphics and filesystem milestones, NIDs, packet/register field layouts and shader encoding facts were cross-checked against the pinned clone; the C++ implementation and tests are Layra's own, and the source files cite the reference files they adapt. No SharpEmu implementation body was copied.

## Architecture observed

The source is split across `SharpEmu.Core`, `SharpEmu.HLE`, `SharpEmu.Libs`, `SharpEmu.GnmMode`, `SharpEmu.ShaderCompiler`, `SharpEmu.ShaderCompiler.Vulkan`, `SharpEmu.GUI`, CLI/debugger projects, and tests. Core contains loader/runtime, CPU context and dispatcher, direct execution, Iced-based x86 decoding used for diagnostics/patching, memory tracking, and CPU emulation helpers. GNM mode owns command and shader-facing logic; shader compilation and Vulkan are separate projects. This separation is a useful architectural boundary for Layra, but it does not make every implementation authoritative PS5 behavior.

Layra currently has a compact native runtime/loader/HLE and a recompiler CPU backend. Its `src/core/gpu` slice now contains a narrow AGC command decoder, GFX10 shader decoder/IR, direct SPIR-V generation and a Vulkan offscreen renderer, all implemented in Layra C++ against the reference's observable layouts. It does not contain SharpEmu's full GNM command interpretation, texture/state pipeline, complete shader compiler or retail rendering path; those remain future integration work.

## Adaptation guidance

- Reuse the concept of a shared CPU context and dispatcher; Layra now exposes `ICpuBackend` while retaining the native implementation and compatibility alias.
- Keep guest process memory and HLE in Layra's existing runtime. CPU engines should consume those interfaces.
- Consider SharpEmu's tracked-memory and diagnostic patterns, but validate them against Layra's ownership and Windows memory implementation.
- Keep GPU work separate: command decoding, shader IR, SPIR-V, Vulkan resource management, and synchronization need their own reviewed milestones.
- Record upstream URL, commit, source file, copyright, SPDX identifier, and modifications for any future adapted implementation.

## Limits of this review

No executable behavior was imported from SharpEmu. The older in-project snapshot revision could not be proven from Git metadata; the separate pinned clone is the revision used for the graphics/filesystem cross-checks. No PS5 hardware specification claim is inferred from either reference.


## Cycle 3 cross-checks

The pinned SharpEmu clone `ef7390c6` was used as a layout reference for AGC user-data, V#/attribute tables,
T#/S# descriptor words, MIMG `IMAGE_SAMPLE` fields and the ScePadData offsets. The Cycle 3 audio NIDs were
cross-checked against SharpEmu and independent registries; this caught that `sceAudioOutOpen` is the six-argument
form `(userId,type,index,length,freq,param)`, so SharpEmu's five-argument read was not copied. Layra's decoders,
SPIR-V and tests are its own implementation. No SharpEmu code body was copied, and no PS5 hardware compatibility
is inferred from the reference.

## Cycle 4 cross-checks

The pinned clone `ef7390c6` was used to cross-check the three exception-handler NIDs
(`sceKernelInstallExceptionHandler`, `sceKernelRemoveExceptionHandler`, `sceKernelRaiseException`) and the
pthread/synchronization identities exercised by the loader-produced guest ELF. Layra's per-process handler table,
scheduler delivery, dedicated exception stack and `(signum,0,0)` calling convention are its own synthetic design:
they are not copied from SharpEmu and are not claimed to match a retail ucontext/handler layout. DTV/TLS block
management, the AGC BGRA8/R32G32B32/stencil/cache additions and the integrated acceptance fixture are Layra
implementations. No SharpEmu code body was copied, and no PS5 hardware compatibility is inferred.

## Cycle 9 cross-checks

The pinned clone `ef7390c6` was used for the guest memory layout and direct-memory ABI. The checked facts are:
16 GiB direct memory plus 448 MiB flexible memory at `GuestMemoryLayout` with 16 KiB pages; `MapDirectMemory2`
taking `(out, len, memoryType, prot, flags, physical, [rsp+8] alignment)`; non-fixed `ReserveVirtualRange`
selecting a sparse/free guest range rather than committing the requested host range; and the
`AllocateDirectMemory` search-bound clamp rules. Layra's interval-map memory backend, free-range allocator,
lazy shared backing, alias merge and HLE handlers are its own GPL-2.0-or-later implementation. The reference
is not a retail compatibility claim, and no SharpEmu code body was copied.

## Cycle 10 cross-checks

The `sceKernelVirtualQuery` 72-byte Gen5 descriptor, direct-offset/memory-type fields and fixed-map `NO_OVERWRITE`
(`0x80`) behavior were checked against SharpEmu's direct-memory implementation and its tests. AnyPS5 PR #686 was
used for the release rule: `sceKernelReleaseDirectMemory` removes the direct allocation but leaves existing virtual
views mapped and readable until `sceKernelMunmap`. The libc++ guard encoding (pending `0x100`, complete `1`) was
confirmed against SharpEmu's C++ ABI exports. Layra's interval-map implementation, HLE handlers and guard code are
its own; no SharpEmu code body was copied, and these cross-checks do not imply retail compatibility.

## Cycle 11 cross-checks

The startup order was checked against SharpEmu's loader/runtime: SharpEmu starts preloaded modules and does not run the main image `DT_INIT`; the guest `_start` calls `_init` itself. Layra now runs dependency initializers and the main `DT_PREINIT_ARRAY`, defers the main `DT_INIT`/init array to guest entry, and marks the main module initialized after entry returns. The synthetic loader and TLS fixtures model a guest `_start` that calls the main initializer exactly once. The search-path names `sce_module`, `sce_modules` and `Media/Modules` were also checked against the reference. Layra's implementation and tests are its own; no SharpEmu code body was copied, and this is not a retail compatibility claim.

## Cycle 17 cross-checks and nightly builds

The refreshed clone `0d1edf0` was used to cross-check the four reached kernel exports and dlsym-by-name behavior: `KernelGetModuleInfoByHandleCore`, `KernelGetModuleListCore` and `TryWriteModuleInfo` (module info 0x160-byte layout with name, base, size, first segment and count), `KernelDebugOutText` (`KernelExports.cs`), `KernelMprotect` (`KernelMemoryCompatExports.cs`), and `DispatchKernelDynlibDlsym`/`ComputePsNid` (`DirectExecutionBackend.Imports.cs`). Layra's handlers, SHA-1 NID code, dynamic trampoline registry and tests are its own; no SharpEmu code body was copied. SharpEmu result enums differ in names/values from Layra's OrbisGen2Result, so Layra keeps its own error codes (`ESRCH` `0x80020003`, `EINVAL` `0x80020016`, `EFAULT` `0x8002000E`).

Nightly builds (`.github/workflows/workflow.yml`, job `nightly`): runs on pushes to `sharpemu/sharpemu` `main` after the init, Windows build and POSIX build jobs. It packages `sharpemu-win-x64-<short-sha>.zip` and `sharpemu-linux-x64-<short-sha>.tar.gz`, then uses a GitHub App token to create a per-nightly commit and prerelease tags `win-x64-<short-sha>` and `linux-x64-<short-sha>` in the `sharpemu/sharpemu-nightly` repository. Release notes record source, full commit, commit date, artifact expiry, version, workflow run URL and changes from `.github/scripts/release-changes.sh`. The build uses .NET SDK `10.0.103` (`global.json`). PR builds post artifact links through `pr-build-links.yml`. These are upstream build facts, not Layra compatibility evidence.
