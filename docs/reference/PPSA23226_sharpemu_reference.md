# PPSA23226 — Black Myth: Wukong SharpEmu reference summary

Source log: `reference logs for LayraPS5/PPSA23226-Black Myth Wukong Sharpemu.log`
(4,795 lines, 652 KB). The log starts at 00:48:08.317 and ends at
01:36:40.716 (48 min 32 s). The user closed the window. This was not a crash.

Reference environment: SharpEmu `0d1edf0` (`sharpemu/sharpemu`, branch `main`,
workflow run 52102942162), package `sharpemu-0.0.9-violet-win-x64`, Windows.
Host: Ryzen 7 5800X, RTX 5070, 32 GB RAM. Console model: PS5 Pro.
Title: Black Myth: Wukong, TitleId PPSA23226, version 01.000.021,
ConceptId 10007144.

Observability caveat: this is a summary log. It does not contain a full HLE
call profile. SharpEmu samples import-result warnings at occurrences 1–8 and
then every 10,000th occurrence, per NID and result pair. It hides expected
negative results by default, and it does not log successful calls. Exact
counts below come only from final performance counters or complete log lines.
Missing counts are marked "not recorded".

## 1. Module load order and timing

| Time | Module | Details |
|---|---|---|
| 00:48:22.195 | `eboot.bin` | Handle 1, base `0x800000000`, size `0x23591EA0`, entry `0x800000080`, ProcParam `0x81F30C4B0`. 2,228 unique imported NIDs and 1,958,297 relocations. |
| 00:48:22.278 | `libc.prx` | Handle 2, base `0x8245BB000`, size `0x1D2938`, 117 imports, 5,840 symbols. DT_INIT `0x8245BB010`. |
| 00:48:22.482 | `libSceNpCppWebApi.prx` | Handle 3, base `0x824996000`, size `0x782120`, 95 imports, 85,652 symbols. DT_INIT `0x824996010`. |
| 00:48:29.442–00:48:30.064 | 10 Ak audio modules | Loaded on demand from `/app0/prx/` through `sceKernelLoadStartModule`. See the table below. |

Module initialization order:

- `libc.prx`: DT_INIT started at 00:48:22.482. Guest entry ran at
  00:48:24.798 and returned 0.
- `libSceNpCppWebApi.prx`: DT_INIT started at 00:48:24.982.
- Eboot main entry started at 00:48:25.242 at `0x800000080`.

Five optional modules did not load at boot because no loaded image named them
as needed modules: `libSceFace.prx`, `libSceFaceTracker.prx`,
`libSceFontGsm.prx`, `libSceJobManager.prx`, `libScePfs.prx`.

### On-demand Ak audio modules

| Time | Module | Handle | Imports |
|---|---|---:|---:|
| 00:48:29.442 | `AkSineTone.prx` | 32 | 4 |
| 00:48:29.527 | `AkSilenceGenerator.prx` | 33 | 6 |
| 00:48:29.621 | `AkParametricEQ.prx` | 34 | 11 |
| 00:48:29.621 | `AkDelay.prx` | 35 | 6 |
| 00:48:29.709 | `AkCompressor.prx` | 36 | 8 |
| 00:48:29.793 | `AkRoomVerb.prx` | 37 | 14 |
| 00:48:29.880 | `AkConvolutionReverb.prx` | 38 | 14 |
| 00:48:29.880 | `AkStereoDelay.prx` | 39 | 13 |
| 00:48:29.975 | `MasteringSuite.prx` | 40 | 25 |
| 00:48:30.064 | `AkMotion.prx` | 41 | 16 |

### VideoOut and first frame

- 00:48:24.982: VideoOut ready at 2560×1440, `B8G8R8A8Unorm`. Host window is
  2560×1440; guest output is 3840×2160.
- 00:48:25.067: splash presented at 3840×2160.
- 00:48:28.377: first frame presented at 3840×2160. This is 20.060 s after
  the log start and 3.135 s after the main entry start.
- 00:48:28.639: first guest frame presented, image `0xBFC0000000`, 3840×2160.
- Presentation uses vsync, `PresentModeMailboxKhr`, 3 swapchain images and
  2 frames in flight. HDR is off. PSSR uses DLSS Auto; the active context uses
  DLSS MaxQuality at 2880×1620 render size for 3840×2160 output.

## 2. Session and gameplay milestones

- 00:48:28.639: first guest frame.
- 00:48:29.351–00:48:29.352: four Bink async threads `BinkAsy0` to `BinkAsy3`.
- 00:48:29.352: Wwise/AK threads start: `AK::IOThread`,
  `AK::JobMgr::Internal-AcmQueue`, `AK::BankManager`, `AK Suspended`,
  `AK::EventManager`.
- 00:48:30.146: 10 native Mono workers and `mono0` start.
- 00:48:35.226: first `SlateLoadingThread` starts. Slate loading threads and
  `Slate.EnableGlobalInvalidation` toggles continue through the session.
- 00:48:35.603: `AK::AudioOutThread` scheduled. One
  `audio_out2.context-query-memory` trace follows, size `0x11640`.
- 00:50:03.889: online status logs show `Role Login Finish`,
  `Entitlement Refresh Finish:True` and `Own Entitlement 0`.
- 01:09:36–01:14:08: Niagara combat emitter messages for
  `NG_mgd_yangjian_wansword_*` and `NG_seq_mgd_yangjian_wansword_02.T`.
- 01:23:48.845: trophy unlock `PPSA23226|1|4|Home is Behind`.
- 01:25:27–01:34:36: Wwise resource-loader event messages recur at 01:25:27,
  01:32:26, 01:32:49 and 01:34:33–01:34:36.
- 01:26:41.706: Niagara emitter message for `GS_Seq_BSSmoke`.
- 01:35:39–01:35:41: `SlateLoadingThread26` to `SlateLoadingThread29` start.
- 01:36:38.549–01:36:38.633: window closes. Guest returns 1.

The user reports that the run passed the Prologue and entered actual gameplay.
The log has no explicit Prologue-end marker. The trophy, combat emitter logs,
continued pipeline compilation and late UI/pipeline activity support that
sequence.

Exit details: `Waiting for the game process to exit`, then
`Vulkan VideoOut window closing; requested=False deviceLost=False`, then
`Host shutdown requested: videoout-window-closed`. During host shutdown,
`DispatchEntry` returns `ORBIS_GEN2_ERROR_NOT_IMPLEMENTED`. The CLI final result
is `ORBIS_GEN2_OK (0x00000000)`. GPU stream outcome is `Completed` with
`fatal=0`.

## 3. Call family counts

SharpEmu does not record per-library or per-export HLE call totals in this log.

| Family | Count in log | Evidence and limits |
|---|---|---|
| AGC submit | 617,005 | Final command-stream `submissions` total. This is a host GPU submission counter, not an AGC export call count. |
| AGC draw / dispatch / flip | Not recorded | No per-export AGC count. One `agc.create_shader` trace line exists at 00:48:35.603. |
| APR | Not recorded | No `libSceApr` call evidence. `FAPREventQueueListener` at 00:48:27.187 is an Unreal guest thread name. |
| Audio | Not recorded | 10 Ak modules load, AK threads start, and one `audio_out2.context-query-memory` trace appears. No AudioOut2/AJM/Ak call totals. |
| VideoOut | Not recorded | Lifecycle lines only: ready, splash, first frame, first guest frame and window close. |
| SaveData | Not recorded | No SaveData lines in this log. |
| Pad | Not recorded | One SDL connect line for a wired DualShock4 at 00:48:22.482 and one `Controls: PS4 Controller connected` line at 00:48:28.377. |
| NP | Not recorded | `libSceNpCppWebApi.prx` loads and initializes. Online task thread and GSE login/entitlement logs appear. No NP export totals. |

### Top sampled exports and thread-exit evidence

These are sampled warning counts or complete informational lines. They are not
total call counts.

| Export | NID | Sampled evidence |
|---|---|---|
| `scePthreadMutexLock` | `9UK1vLZQft4` | 49 `DEADLOCK` warning samples from 00:48:27.018 to 01:36:28.519. Occurrences 1–8 and 10,000–410,000 appear. At least 410,000 failed calls; below 420,000 by the sampling rule. |
| `pthread_exit` | `FJrT5LuUBAU` | 67 logged `Guest entry exit ... reason=pthread_exit` lines from 00:48:27.288 to 01:36:17.486. |
| `sceKernelAllocateMainDirectMemory` | `B+vc2AO2Zrc` | 8 `TRY_AGAIN` warnings at 00:48:24.798. |
| `sceKernelLoadStartModule` | `wzvqT4UqKX8` | 8 `NOT_FOUND` warnings at 00:48:30.231. |
| `pthread_mutex_destroy` | `ltCfaGr2JGE` | 8 `BUSY` warnings at 01:24:01.158–01:24:01.159. |
| `sceHttpSendRequest` | `1e2BNwI-XzE` | 8 warnings with result `-2143068158` (`0x80436002`) from 00:48:34.485 to 00:50:35.870. |
| `sem_trywait` | `WBWzsRifCEA` | 8 warnings with result `-1` from 00:48:31.079 to 00:48:33.645. |
| `sceKernelRmdir` | `naInUjYt3so` | 2 `NOT_FOUND` warnings at 00:48:27.824. Exact count 2. |
| `sceKernelMkdir` | `1-LFLmRFxxM` | 2 `NOT_FOUND` warnings at 00:48:27.730 and 00:48:34.485. Exact count 2. |

For entries with 8 samples, the total is at least 8 and below 10,000; no
10,000th sample appears. Import successes are not logged, so these warnings
do not give total call counts. `Import#` values are dispatch sequence numbers,
not error counts.

## 4. GPU totals

Final `[LOADER][PERF]` counters at 01:36:38.633:

| Counter | Total |
|---|---:|
| Command-stream submissions | 617,005 |
| Command-stream slices | 6,448,484 |
| Blocked retries | 2,174,426 |
| Outcome / fatal | `Completed` / 0 |
| Shader programs | 3,207 |
| Shader permutations | 3,383 |
| Shader compiles | 3,383 |
| Graphics pipelines | 2,207 |
| Compute pipelines | 1,072 |
| Heap sets | 6,461,679 |
| Push sets | 8,970,934 |
| Shader-data fallbacks | 1,501 |
| Device-address programs | 2 |

Other final GPU memory counters: mapped 28,037; unmapped 65; resolved faults
3,294,655; declined faults 0; mapped-content invalidations 28,037;
mapped-content owned 8,947; lazy covered writes 0.

Pipeline logs also show 1,112 slow pipeline creation lines, 695 graphics
pipeline library compile lines and 739 optimized-pipeline replacement lines.
The optimized replacement counter reaches 2,066 at 01:36:19.079.

## 5. Unresolved `BDDZwF5kuTc` (`sceUsbStorageInit`)

- Reference mapping: shadPS4 aerolib maps `BDDZwF5kuTc` to `sceUsbStorageInit`
  (`reference code for LayraPS5/shadPS4/scripts/aerolib.inl:35486`;
  `usbstorage.cpp:488` exports it from `libSceUsbStorage`).
- SharpEmu has no export for this NID in this build.
- Hit time: 00:48:29.258, after the first guest frame at 00:48:28.639 and
  before the Bink/AK threads at 00:48:29.351 and first Ak module at
  00:48:29.442.
- Context: `ret=0x80284BCD3`, `rdi=0`, `rsi=0`, `rdx=0x81FC7D880`, `rcx=5`,
  `r8=0x81368ADCE`, `r9=0`. The log shows one call: occurrence 1 only, with no
  occurrence 2–8 sample.
- Return: SharpEmu's unresolved-import path sets RAX to
  `ORBIS_GEN2_ERROR_NOT_FOUND` (`0x80020002`, sign-extended in RAX) and keeps
  executing. The guest does not retry or stop. Bink/audio startup, module
  init, online login, UI loading and gameplay all continue after this call.

## 6. `B+vc2AO2Zrc` (`sceKernelAllocateMainDirectMemory`) `TRY_AGAIN` loop

Reference identity: `SharpEmu/src/SharpEmu.Libs/Kernel/KernelMemoryCompatExports.cs:3478-3479`
defines NID `B+vc2AO2Zrc` as `sceKernelAllocateMainDirectMemory`.

The log shows 8 consecutive calls at 00:48:24.798 inside the `libc.prx`
DT_INIT sequence, after "Calling guest entry..." and before `libc.prx`
returns 0. All 8 calls use the same return address `0x8029D53A8`, alignment
`0x10000`, memory type `0xC` and output pointer `0x7FFFF01FFEC8`. The request
size halves each time:

| Sample | Requested size | MiB |
|---:|---:|---:|
| 1 | `0x336000000` | 13,152 |
| 2 | `0x19B000000` | 6,576 |
| 3 | `0xCD800000` | 3,288 |
| 4 | `0x66C00000` | 1,644 |
| 5 | `0x33600000` | 822 |
| 6 | `0x19B00000` | 411 |
| 7 | `0xCD80000` | 205.5 |
| 8 | `0x66C0000` | 102.75 |

Why `TRY_AGAIN`: SharpEmu allocates from the `_directAllocations` map.
`KernelAllocateMainDirectMemory` calls
`TryAllocateDirectMemoryLocked(0, _directAllocations.Capacity, length,
effectiveAlignment, memoryType, _directAllocations.Capacity, ...)`. If the map
has no free 16 KiB-aligned span of that size, the function returns
`ORBIS_GEN2_ERROR_TRY_AGAIN` (`0x80020023`). Failed attempts do not change the
map.

The base map capacity is `GuestMemoryLayout.DirectBytes` = 16,384 MiB (16 GiB).
SharpEmu replaces this with a title budget from `param.json`
(`TitleMemoryBudget.ForPs5`), which can remove flexible memory and page-table
space and can add the PS5 Pro extra pool. This log does not print the active
budget, and `SHARPEMU_LOG_DIRECT_MEMORY` was not enabled. The direct result is
that even the final 102.75 MiB request found no free aligned span at that
time. The log cannot separate pool capacity from earlier allocations.

Why 8 times: the caller retries with half the size after each failure. After
the eighth failure, it stops and returns from `libc.prx` DT_INIT with status 0.
The runtime then starts `libSceNpCppWebApi.prx` init at 00:48:24.982, presents
the splash at 00:48:25.067, starts eboot main entry at 00:48:25.242 and reaches
the first frame at 00:48:28.377. The failed direct-memory request does not stop
boot or gameplay.

## 7. Sequence phases and new call-family evidence

Phase boundaries use the log timestamps. "Settings/UI" is inferred from UI
activity; the log does not print a settings or options marker.

1. **Boot and startup — 00:48:08.317 to 00:48:28.639.**
   Loader, eboot, `libc.prx`, `libSceNpCppWebApi.prx`, direct-memory retry loop,
   controller connect, AGC/RHI threads, splash, first frame and first guest
   frame.
   - New families visible: **libKernel** (direct-memory allocation and
     `sceKernelBatchMap` trace), **VideoOut** (ready, splash, first present),
     **Pad** (SDL DualShock4 connect at 00:48:22.482), **NP**
     (`libSceNpCppWebApi.prx` load and DT_INIT start) and **AGC** (RHI,
     submission and viewport threads; PSSR/DLSS). AGC host setup starts here.

2. **Prologue — 00:48:28.639 to 01:23:48.845.**
   Bink threads, 10 Ak modules, AK/audio threads, Mono workers, Slate loading
   threads 1–16, online login/entitlement, DLSS MaxQuality, `yangjian_wansword`
   Niagara combat emitter messages and trophy `Home is Behind`.
   - New families visible: **Audio** (10 Ak modules, AK threads,
     `audio_out2.context-query-memory` trace) and **NP/online** (online task
     thread and GSE login/entitlement logs). Bink media threads and Slate UI
     loading threads also appear. **APR** and **SaveData** have no call
     evidence. `sceKernelMkdir`, `sceKernelRmdir`, `sceHttpSendRequest`,
     `sem_trywait` and `sceKernelLoadStartModule` failures are also visible.

3. **Settings/UI access (inferred) — 01:23:55.658 to 01:25:29.453.**
   `Slate.EnableGlobalInvalidation` turns false at 01:23:55.658.
   `SlateLoadingThread17` to `SlateLoadingThread25` start from 01:23:56.251 to
   01:24:28.502. Eight `pthread_mutex_destroy` samples return `BUSY` at
   01:24:01.158–01:24:01.159. Many graphics pipelines compile. Wwise event
   messages appear at 01:25:27.371 and 01:25:27.858. Slate invalidation turns
   true at 01:25:29.453.
   - New call-family evidence: no new family from the requested list. The new
     sampled failure is **libKernel** `pthread_mutex_destroy` (`ltCfaGr2JGE`)
     returning `BUSY`. No APR or SaveData calls appear. The log has no explicit
     settings label, so treat this phase as a UI/settings window inferred from
     behavior.

4. **Gameplay — 01:25:29.453 to 01:36:38.633.**
   Wwise event messages at 01:32:26, 01:32:49 and 01:34:33–01:34:36,
   `GS_Seq_BSSmoke` Niagara message at 01:26:41.706, continued graphics and
   compute pipeline compiles, Slate loading threads 26–29 at 01:35:39–01:35:41
   and the optimized pipeline count reaching 2,066 at 01:36:19.079. The window
   closes at 01:36:38.549.
   - New call-family evidence: no new family from the requested list. AGC,
     audio and VideoOut continue. No APR or SaveData call evidence appears.

No code changes were made from this reference log.
