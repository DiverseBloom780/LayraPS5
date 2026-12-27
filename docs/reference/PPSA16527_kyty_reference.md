# PPSA16527 — The Cosmic Shake Kyty reference summary

This document is a summary/count extraction from the KytyPS5 reference log for
`PPSA16527` (`EP4389-PPSA16527_00-THECOSMICSHAKPS5`, version `01.000.001`,
`ATTRIBUTE=0`, `ATTRIBUTE3=0`, `USER_DEFINED_PARAM_1=0`). It records observed
behavior and counts, not raw log content, and compares it with LayraPS5's
current implementation.

Reference environment: KytyPS5-2026-12-04-d3e3251, Windows, Ryzen 7 5800X
(16 threads), RTX 5070, Vulkan 1.4.357, 1920x1080 window, SDR. Log size:
27.2 MB, 777,233 lines.

Observability caveat: Kyty's HLE call log prints arguments but not most return
values. Only observed returns/errors are reported below (for example
`module_start() result = 0`, missing-file diagnostics, and
`SystemServiceParamGetInt` outputs). Kyty source was consulted only to map log
fields and flag source-backed inferences.

Crash note: `Unhandled host exception: type=1 code=3221225477 pc=0x9058caa08 access=1 address=0x9314`

## 1. Loader and module mapping

Only three modules were loaded, in this order:

| Order | Module | Base | Base size / mapped size | Entry | TLS |
|---:|---|---|---|---|---|
| 1 | `eboot.bin` | `0x900000000` | `0xa919c10` / `0xa91c000` | `0x900000080` | base `0x907eb4000`, init 0, size 32 |
| 2 | `libc.prx` | `0x910000000` | `0x143810` / `0x144000` | `0x910000000` | base `0x91010c000`, init 384, size 1136 |
| 3 | `libSceNpCppWebApi.prx` | `0x920000000` | `0x7958c0` / `0x798000` | `0x920000000` | size 0 |

Module 3 was loaded when sysmodule ID 277 was requested; its
`module_start()` result was observed as 0.

Segment summary:

- `eboot.bin`: Execute `0x900000000` (99,555,372 file / 99,565,568 mem);
  Read `0x905ef4000` (33,279,156 / 33,292,288); RW `0x907eb4000`
  (12,743,424 / 12,746,752); RW `0x908adc000` (819,040 / 4,407,296);
  NoAccess `0x908f0dc10` (27,306,024 / 27,312,128).
- `libc.prx`: `0x910000000` (812,002 / 819,200); `0x9100c8000`
  (270,886 / 278,528); `0x91010c000` (15,336 / 16,384); `0x910110000`
  (15,224 / 32,768); NoAccess `0x910117810` (172,912 / 180,224).
- `libSceNpCppWebApi.prx`: `0x920000000` (4,101,010 / 4,112,384);
  `0x9203ec000` (1,725,580 / 1,736,704); `0x920594000` (9,264 / 16,384);
  `0x920598000` (216 / 16,384); NoAccess `0x9205998c0`
  (2,066,488 / 2,080,768).

Process parameters and startup metadata:

- Command line: `argc=1`, `argv[0]=""`, `envp=0x7efdf3ef8`; the command line
  read returned 42 bytes and named `../../../CosmicShake/CosmicShake.uproject`,
  followed by a 0-byte read.
- SFO fields: title `PPSA16527`, app `EP4389-PPSA16527_00-THECOSMICSHAKPS5`,
  version `01.000.001`, `ATTRIBUTE=0`, `ATTRIBUTE3=0`,
  `USER_DEFINED_PARAM_1=0`; no SfoGet log was present.
- `KernelAioInitializeImpl` parameter size `0x3c`.
- `AppContentInitialize`: init_param `0x7efdf2820`, boot_param `0x7efdf27e0`,
  title ID `PPSA16527`.
- `TemporaryDataMount2`: option 0, mount `/temp0`.
- PlayGo initialization: buffer `0x2001c10000`, size 2097152, reserved 0.
- Import relocation count: 1,148.

## 2. Memory model

Startup configuration: flexible memory 448 MiB, direct memory 12288 MiB,
page size 16 KiB.

Virtual reservations (both flags 0, non-fixed requests):

| Hint/input | Length | Alignment | Returned base |
|---|---|---|---:|
| `0x1000000000` | `0x8000000000` | `0x200000` | `0x1000000000` |
| `0x1000000000` | `0x4000000` | `0x4000` | `0x9000000000` |

The reported VA layout was `0x1000000000`–`0x8fc0000000` for general memory
and `0x8fc0000000`–`0x9000000000` for the frame buffer.

Direct memory allocation: 35 attempts, 17 success and 18 failure. All requests
used memory type 12 and search range `0`–`0x300000000`. Successful allocations:

| Physical offset | Length |
|---:|---:|
| `0x0` | `0x200000` |
| `0x200000` | `0x8000` |
| `0x210000` | `0x12c00000` |
| `0x12e10000` | `0x180000000` |
| `0x192e10000` | `0xc0000000` |
| `0x252e10000` | `0x60000000` |
| `0x2b2e10000` | `0x30000000` |
| `0x2e2e10000` | `0x18000000` |
| `0x2fae10000` | `0x3000000` |
| `0x2fde10000` | `0x1800000` |
| `0x2ff610000` | `0x600000` |
| `0x2ffc10000` | `0x300000` |
| `0x2fff10000` | `0xc0000` |
| `0x2fffd0000` | `0x30000` |
| `0x208000` | `0x210000` |
| `0x420000` | `0x1fe0000` |
| `0x2400000` | `0x1fe0000` |

The 18 failed requests were aligned to `0x10000` and had descending sizes:
`0x300000000`, `0x180000000`, `0xc0000000`, `0x60000000`, `0x30000000`,
`0x18000000`, `0xc000000`, `0x6000000`, `0x3000000`, `0x1800000`,
`0xc00000`, `0x600000`, `0x300000`, `0x180000`, `0xc0000`, `0x60000`,
`0x30000`, `0x10000`.

Mapping behavior:

- About 11,889 direct-map operations were logged. 11,884 batch entries had
  `num_entries=1`, flags `0x10`, protection `0xf2`, type `0x0c`, sizes from
  16 KiB to `0x5f00000`; 8,811 were `0x10000` entries. Total mapped direct
  memory was about 4.69 GiB, at guest VA `0x1000000000` upward and direct
  offsets `0` through `0x13a590000`.
- Non-batch maps: `0xfe0000000` size `0x200000` (direct offset 0, flags 0,
  align `0x200000`); `0x9000000000` size `0x8000` (direct `0x200000`, flags
  `0x400010`); `0x9000008000` size `0x210000` (direct `0x208000`, flags
  `0x400010`); frame buffers `0x8fc0000000` and `0x8fc2000000`, each size
  `0x1fe0000` (direct `0x420000` and `0x2400000`).
- Flexible memory: one named map at `0x2000a8000`, size 524288 bytes, RW,
  flags 0, name `0000001000E3D670`. Only 512 KiB of the 448 MiB flexible pool
  was used.

Release and reuse:

- One release/unmap was logged: `start=0x210000`, `len=0x12c00000`.
- The released range was later reused by allocations at `0x208000`, `0x420000`
  and `0x2400000`.
- No explicit alias-unmap event was printed. Kyty's source path
  (`ReleaseDirectMemoryInternal`) unmaps all virtual views of released direct
  memory; the log only directly proves that the physical range became reusable.

## 3. HLE sequence by phase

### Initialization cluster

1. Command-line read (42 bytes, then 0 bytes) for
   `../../../CosmicShake/CosmicShake.uproject`.
2. `KernelAioInitializeImpl` with parameter size `0x3c`.
3. Sysmodule ID 180 load, then `AppContentInitialize` with the parameters in
   section 1.
4. `TemporaryDataMount2` mounting `/temp0` (option 0).
5. PlayGo init and related PlayGo file access; four `Can't open` diagnostics.
6. Missing `.uproject` lookup, then `/app0` and pak directory listings.

### Sysmodule sequence

41 sysmodule-load log lines covered 26 distinct IDs. Sequence of distinct IDs:

`180, 131, 277, 25, 231, 157, 272, 172, 168, 164, 269, 171, 204, 275, 27,
261, 271, 149, 150, 6, 165, 207, 136, 166, 267, 160`.

ID 277 loaded `libSceNpCppWebApi.prx` and its `module_start()` returned 0
(L22890). Other sysmodule return values were not printed. Several IDs repeated
in later clusters (including 277, 25, 231, 157; and 204, 275, 261, 172, 168,
164, 269, 171, 272, 27).

### Network, NP, JSON and related services

The sequence began around 1.355 s:

- `NetPoolCreate("simple", 16384, flags=0)` returned pool ID 1.
- `SslInit(1572864)` produced SSL ID 131072.
- `HttpInit(pool=1, ssl=131072, pool_size=1048576)` produced HTTP context
  65536.
- `HttpCreateTemplate(65536, user_agent="-UE4/0.1", http_ver=2,
  auto_proxy=1)`.
- `NetPoolCreate("PS5_WebApi", 16384, flags=0)` returned pool ID 2.
- `SslInit(262144)` produced SSL ID 131073.
- `Http2Init(pool=2, ssl=131073, pool_size=524288, max_concurrent=1)`
  produced context 1.
- `NpWebApi2Initialize(http_ctx=1, pool_size=1048576)` produced lib context 1.
- `NpWebApi2PushEventCreateHandle(lib_ctx=1)`.
- `JsonInitializerInitializeV1(self=0x1000e3d640,
  init_param=0x7efdf2180)`.
- `NpUniversalDataSystemInitialize(size=16, pool_size=262144)`.
- Callback registration with function `0x9012e5490` and userdata
  `0x1200e01c10`.
- `VoiceQoSInit(mem_block=0x20038e0000, size=262144,
  app_type=536870912)`.
- `ShareInitialize(heap=131072, priority=700, affinity=0x1fff)`.
- `ResolverMemBlock(4096)` returned block ID 3;
  `NetResolverCreate("SonyResolver", mem_block=3)`.
- `NpEntitlementAccess` calls with `user_id=1000`, `service_label=0`; list
  calls for count 0 and count 3 with a result pointer.

### System service

Observed `SystemServiceParamGetInt` outputs: param 1 = 1 (twice), param 4 =
180, param 5 = 0. A system event with value `0x10000003` was logged at L48227
(about 1.520 s).

### Save data

- UserSettings mount: sysmodule ID 160, size 786432; `Mount3` user 1000,
  filesystem `UserSettings`, blocks 96, system blocks 0, mount mode 1,
  resource 1.
- The game unmounted `/savedata0`, performed `DirNameSearch` (1024), mounted
  again, opened/read 1358 bytes, then unmounted.
- AutoSave0/1/2 reads at L210697–L210759 were 11740, 15866 and 16760 bytes.
- Totals: `Mount3` 15 (5 with mount mode 1/blocks 96; 10 with mount mode
  32/blocks 48), `DirNameSearch` 16, `Umount2` 15, `Prepare` 10, `Commit` 10,
  `GetParam` 30 (types 1, 2, 3; buffer sizes 128, 128, 1024; 10 each).
- Ten commit cycles ran; write sizes were 9882, 15866, 16339, 17147, 19340,
  20211, 20581, 22036, 22392 and 22525 bytes. All logged create/write
  operations were `[ok]`. Each cycle was mount → prepare(0) →
  create/write/close → three `GetParam` calls → commit(resource 1, mode 0) →
  unmount.

### Dialogs, user, trophies and UDS

- No dialog calls were observed; only unresolved `PlayerInvitationDialog`
  imports.
- No explicit user-service call was logged; user ID 1000 is inferred from
  SaveData and Pad calls.
- 44 trophy definitions were loaded. No UDS extraction rules were present in
  `/app0/sce_sys/uds/uds00.ucp`. UDS events were created for
  `activityTerminate`, `activityAvailabilityChange` and `activityStart`;
  property arrays followed.

### Tolerated errors

- Four PlayGo `Can't open` diagnostics.
- Missing `.uproject` and `global.utoc`.
- About 8,393 "file not found" `KernelStat` results (7,924 unique paths):
  7,671 `.ini`, 54 `.bin`, 8 `.locres`, 3 `.txt`, 1 `.uproject`, 1 `.utoc`,
  plus directory/other paths.
- Six missing paths reported by APR resolution: four ICU language/region files,
  the current `en_us.res`, and `saved/preferences/editorkeybindings.txt`.
- Missing map `/app0/cosmicshake/content/cs/maps/gloveworld` at L721932.
- No numeric errno was printed for these; they were tolerated through the
  remaining run.

## 4. File IO

Totals: `KernelStat` 8,739 (8,218 unique); not-found stat diagnostics 8,393
(7,924 unique); file opens 6; directory opens 5; reads 107; writes 13; creates
14; closes 25; `KernelFstat` 9; lseek 8; unlink 0.

Directory listings: `/app0/..` (14 entries), paks directory twice (3 entries
each; `cosmicshake-ps5.pak` is present), crash-report client directory (6
entries), and `content/movies` (4 entries).

File access order and sizes:

1. Startup command-line reads (42 bytes, then 0 bytes) and missing `.uproject`,
   PlayGo files, app0 listing, then paks listing.
2. Movie `/app0/.../movies/sbcs_legal.bk2`: 101 reads — sizes 44, 4, 1648,
   129376, then mostly 131072 bytes. The movie opened around 2.886 s.
3. UserSettings save: 1,358-byte read around 2.920 s, with mount/unmount and
   directory searches before it.
4. AutoSave0/1/2 reads (11,740 / 15,866 / 16,760 bytes), then ten write cycles
   totaling the sizes in section 3; the first save write was logged around
   1:19.815.
5. All create/write diagnostics were `[ok]`.

## 5. Threads and synchronization

- Main thread plus 71 worker threads (run-begin IDs 2–72; 70 `PthreadCreate`
  trace entries). 65 workers used entry `0x901b60b80`; 6 used Bink entry
  `0x90532ba30`.
- All observed creations used priority 700, scheduling policy 1, guard 4096,
  inherit flags 4 and detach 0.
- Stack sizes: 1,310,720 bytes ×43; 1,441,792 ×21; 1,146,880 ×4; 1,081,344 ×2;
  1,572,864 ×1.
- Affinity masks: `0xff` ×64, `0x3f` ×6, `0x1fff` ×1.
- Named GPU worker threads created around 1.573–1.574 s:
  `AgcViewportThread` (ID 47), `RHIFrameOffsetThread` (48),
  `RHIFrameFlipThread` (49).
- Synchronization trace counts: `RwlockInitNamed` 71,928;
  `RwlockDestroy` 65,642; `CondWait` 42,695; `MutexInitNamed` 13;
  `CondInitNamed` 3; `CondDestroy` 20; `Join` 6; `Setaffinity` 23;
  `Getaffinity` 6; `PthreadCreate` 70; `PthreadExit` 0. The synchronization
  table showed 72,208 rwlock inits and 65,648 destroys. Library mutex/cond
  names included 7 `SceLibc_Mtx` and 21 `SceLibc_Cnd` lines.
- Rwlock traffic dominates by more than an order of magnitude over mutexes;
  `CondWait` is the second dominant primitive.

## 6. GPU and video

- VideoOut buffer attribute: `sceVideoOutSetBufferAttribute2` pixel format
  `0x8000000000000000`, tiling 0, 3840×2160, option 0.
- `RegisterBuffers2`: start 0, count 2, set 0, aspect 0, pitch-in-pixel 0,
  option 0, category 0; buffers `0x8fc0000000` and `0x8fc2000000` with null
  metadata. `rate=0`; top/bottom 0.
- VideoOut queue creation was at L79652 (about 1.572 s), followed by the three
  GPU worker threads.
- First GPU submission: `GraphicsRenderDispatchDirect` compute buffer fill at
  L80570, about 1.590 s — roughly 18 ms after the VideoOut queue/worker setup
  and after startup shader-directory stats at 1.368 s. Movie and save reads
  happen later (2.886–2.920 s), with further dispatch bursts at 2.921–3.000 s.
  Total dispatch logs: 32 (28 buffer fills, 4 image clears).
- Pipeline/shader cache: precompiled cache loaded before run (shader cache
  11.2 MB; 528 programs, 600 modules, 544 pipelines compiled in 238 ms; saved
  31.51 MB at L578848). A PlayStation shader recompile phase began around
  3:55 (hash `0x38f4d0756c60ddee`); BDA shader memory access was enabled
  around 4:20 (L609911).
- Window swapchain recovered around 3.059 s (L119616).
- Flip rate / vblank cannot be measured from this log: no flip or vblank
  diagnostics were emitted, only the buffer registration rate of 0.
- Resolution shown: buffer attribute is 3840×2160; the host window is
  1920×1080. No resolution-status query was logged.

## 7. Audio and input

### Audio

- No AudioIn calls were logged.
- AudioOut2 context 1: query memory `0x10b20`; buffer `0x1740e9a000`, size
  `0x10b20`, queue depth 2, grain count 256.
- AudioOut2 context 2: query memory `0x11640`; buffer `0x1760e02040`, queue
  depth 4, grain count 256.
- AudioOut2 user/handle opens: user 255 → handle 1, user 1000 → handle 2,
  user 255 → handle 3.
- Ports: context 1 port `0x4000`, port type 0, data format `0x800`, 48 kHz
  (SDL device 48 kHz, 8-channel float, format `0x8120`);
  context 1 port `0x8001`, port type 3, data format `0x100`, 48 kHz
  (SDL 48 kHz, 1-channel float);
  context 2 port `0xc400`, port type 0, data format `0x881`, 48 kHz
  (SDL 48 kHz, 8-channel S16, format `0x8010`). SDL reported 2-channel
  format `0x8120` interleaved; audio open began around 2.704 s.
- AJM/ATRAC9 was initialized 2,024 times (48 kHz mono/stereo variants) and
  logged 11,683 instance/input decode lines.

### Input

- `PadOpen`: user_id 1000, type 0, index 0, param 0 → handle 1
  (L79701–L79704, about 1.57 s).
- `PadSetVibrationMode`: handle 1, mode 2 (L79705–L79706).
- Two single-field `user_id = 1000` lines at L79707–L79708.
- The dominant repeated call is a single-field `handle = 1` line: 198,304
  occurrences in 9,347 bursts (9,235 runs of 21, 56 of 42, 15 of 63). It
  starts at L118429, immediately after `RTHeartBeat 1`, and continues to
  L777205. Median inter-burst gap is about 33 ms (approximately 30 Hz). The
  exact source function is ambiguous because Kyty logged only the field; the
  candidates are `PadGetTriggerEffectState`, `PadClose`, PlayGo and Trophy
  single-handle logs.
- SDL input activity: 44,263 controller-axis lines for controller 2; 137 button
  downs and 137 button ups; 1,545 mouse-motion lines; 4 mouse-enter lines;
  controller 2 assigned to player 1.

## 8. LayraPS5 comparison and ranked gaps

Ranking prioritizes blockers for Atlas/Requiem-style retail boot paths: early
module loading, execution-time HLE imports, synchronization, GPU submission
and mandatory startup services.

| Rank | Behavior | Kyty reference | Layra current | Match/differ/missing | Boot-blocking or not |
|---:|---|---|---|---|---|
| 1 | Retail GPU/AGC submission and shaders | 32 compute dispatches starting at 1.590 s; precompiled pipeline cache (528 programs/544 pipelines); PS shader recompile and BDA enabled | AGC type-3 parser handles `DispatchDirect` packets and partial GFX10 shader decode/SPIR-V/Vulkan pipeline cache exist, but no retail Gnm/Agc HLE submission exports and no Kyty-style shader cache/BDA path | Missing (substantial partial core) | Yes — first GPU work occurs at about 1.59 s on the boot path |
| 2 | Sysmodule loading and guest PRX dispatch | 41 load lines, 26 IDs; ID 277 loads `libSceNpCppWebApi.prx`, `module_start()` result 0 | `sceSysmoduleLoadModule` returns success only for 12 whitelisted IDs; 16 observed IDs (incl. 277) return `NOT_FOUND`; it does not dynamically load a guest PRX for a sysmodule ID. Loader can pre-load guest dependencies if files exist | Differ | Yes — early init cluster; unresolved NpCppWebApi imports are fatal in retail dumps |
| 3 | NP/network/JSON/UDS startup chain | NetPool, SSL, Http/Http2, NpWebApi2, PushEventCreateHandle, JsonInitializer, UDS, VoiceQoS, Share, NetResolver, EntitlementAccess calls all occur by about 1.36 s | Only NetPoolCreate/Destroy/Stats, SslInit, Http2Init, NpWebApi2Initialize, NpSessionSignalingInitialize, NpEntitlementAccessGetSkuFlag, NpCreateAsyncRequest and NpCheckNpReachability are registered; HttpInit, HttpCreateTemplate, PushEventCreateHandle, Json2, real UDS, VoiceQoS, Share, Resolver and entitlement-list calls are absent; several present stubs only return synthetic IDs/zero state | Missing/differ | Yes — startup cluster before rendering/saves |
| 4 | Push-lock synchronization | RwlockInitNamed 71,928, RwlockDestroy 65,642; CondWait 42,695; fewer than 15 mutex inits | Thread API, host mutexes, cond vars, semaphores and event flags are implemented; no `Rwlock` symbol or `scePthreadRwlock*` export exists in `src` | Missing | Yes — worker startup and engine synchronization depend on rwlocks |
| 5 | SaveData backend | Full `Mount3`/`Umount2`/`DirNameSearch`/`GetParam`/`Prepare`/`Commit` cycle; UserSettings 1,358-byte read; 10 autosave writes | Only `sceSaveDataInitialize3` stub returns 0; no Mount/Umount/DirNameSearch/Prepare/Commit/GetParam exports or backing service | Missing | Yes for settings/save initialization (first read at about 2.92 s); exact fatal point unconfirmed |
| 6 | AudioOut2 and AJM/ATRAC9 | Two AudioOut2 contexts, three ports, 2,024 AJM initializations and 11,683 decode lines, starting about 2.70 s | Only legacy AudioOut Init/Open/Output/Close/GetPortState with type 0/1/2 (mono/stereo/8-channel); no AudioOut2 or AJM/ATRAC9 exports | Missing | Yes when the title reaches audio init/import calls (likely import-time fatal if called) |
| 7 | Kernel file API breadth | Lists directories (app0, paks, crashreportclient, movies), stats 8,739 paths, opens/reads/writes saves and movie files | Seven file exports (Open/Close/Stat/Fstat/Read/Lseek/Write) plus POSIX aliases; GuestFileSystem implements Mkdir/Unlink/Rename internally but no directory, mkdir, unlink, rename, async-IO, chmod, truncate or fsync exports are registered | Differ/missing | Potential/Yes for content scanning — Kyty lists app0 and paks during startup; exact directory NID used by this title is not in the log |
| 8 | SystemService parameter values | `ParamGetInt`: 1→1 (twice), 4→180, 5→0; event `0x10000003` | `sceSystemServiceParamGetInt` writes 0 for every parameter; no SystemService event export found | Differ/missing | Potential — game may branch on language/region/status values; not proven fatal |
| 9 | User identity | SaveData and Pad calls use user_id 1000 | `sceUserServiceGetInitialUser` returns `0x10000000` (SharpEmu-style slot encoding); SaveData/Pad services are missing or do not propagate this consistently | Differ | Potential — affects user-bound SaveData/Pad calls; not independently proven fatal |
| 10 | Direct-memory layout and release alias policy | 12 GiB direct, direct VA `0x1000000000`–`0x8fc0000000`, frame-buffer VA `0x8fc0000000`–`0x9000000000`, main base `0x900000000`; first-fit with released-hole reuse; source unmaps aliases on release | 16 GiB default direct (`LAYRA_DIRECT_MEMORY_SIZE` override), direct virtual window `0x200000000`–`0x600000000`, main base `0x800000000`; first-fit; release leaves aliases mapped unless `LAYRA_RELEASE_UNMAP_ALIASES=1` | Differ | Potential — address assumptions differ; not yet proven boot-blocking on its own |
| 11 | Proc parameters, SFO and command line | argc/argv/envp, SFO attributes, command-line file read, AppContent init params, title ID, PlayGo init buffer | Loader uses `param.json` title/version/title metadata and generic runtime mounts; no SFO/ATTRIBUTE/proc-param/command-line population; `sceKernelGetProcParam` returns null when no proc-param block is set | Missing/differ | Potential — titles that read SFO attributes, command line or AppContent parameters may fail early |
| 12 | Flexible memory pool | One 512 KiB named flexible map from 448 MiB pool | 448 MiB flexible pool with named-map, available/configured query exports; name/flags validation implemented | Match (pool), differ (layout) | No |
| 13 | Direct map flags/protection/type and spare mappings | Flags `0x400010`, protection `0xf2`, type `0x0c`; non-batch maps at `0xfe0000000`, `0x9000000000`, `0x9000008000`, framebuffers | Direct2 map/reserve/release/munmap/query exports exist; fixed flag `0x10` and no-overwrite `0x80` are modeled, other flags such as `0x400000` have no dedicated semantics; framebuffer placement is guest-driven by VideoOut | Differ/partial | No (unless a title depends on exact returned VA/flag semantics) |
| 14 | VideoOut presentation | 3840×2160 `0x8000000000000000` buffers, pitch-in-pixel 0, option 0, `rate=0`; flip/vblank rate unobservable | Accepts the observed format/geometry/pitch=0/option 0; copies guest buffer on flip; `SetFlipRate` only stores rate. Resolution status is fixed 1080p SDR 59.94 Hz; no vblank pacing | Match for registration; differ for pacing/status | No — presentation works only at the reduced pacing/status semantics |
| 15 | PlayGo/AppContent/Dialog stubs | PlayGo missing files are tolerated; AppContent init receives parameters; dialog calls are absent | AppContent, PlayGo, dialog, UDS, entitlement and related NIDs are generic success stubs; outputs/arguments are not modeled (only a few real compat handlers override stubs) | Differ/partial | Potential — stubs return success without required outputs; tolerated PlayGo file errors are not exercised |
| 16 | TLS and module mapping | TLS sizes/setup: eboot 0/32, libc 384/1136, NpCppWebApi 0; three modules only | Guest TLS manager supports static/dynamic TLS modules with per-thread TCB/DTV; module bases/dependency order differ, and dynamic sysmodule-loaded PRXs are not loaded | Match (feature)/differ (bases and dynamic loading) | Potential — depends on module loading rank 2 |
| 17 | Pad extras | `PadSetVibrationMode(handle=1, mode=2)` plus high-rate per-handle trigger/state polling | PadInit/Open/Close/ReadState/Read/SetVibration registered; `PadSetVibrationMode` and `PadGetTriggerEffectState` are not registered; trigger-effect state is not modeled | Missing/differ | No for boot (input path only), unless an unguarded import call is made |
| 18 | Audio legacy path | Reference uses AudioOut2, not legacy AudioOut; no AudioIn | Legacy AudioOut service with mono/stereo/8-channel conversion and SDL pumping; no AudioOut2/AJM | Missing for this title's path | Covered by rank 6 |

No implementation changes were made from this gap list; it is reported for
batch selection.
