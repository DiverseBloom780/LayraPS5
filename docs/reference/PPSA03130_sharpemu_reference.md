# PPSA03130 — Sniper Ghost Warrior Contracts 2 SharpEmu reference summary

Source log: `reference logs for LayraPS5/PPSA03130-20261227-013336.log`
(1,435 lines, 210 KiB). The log starts at 01:33:36.850 and ends at
01:48:50.420 (about 15 min 14 s). It was closed by the user after the game
reached its first frame and unlocked a trophy.

Reference environment: SharpEmu 242d0a0 (`sharpemu/sharpemu` main),
`sharpemu-0.0.9-violet-win-x64`, Windows, Ryzen 7 5800X, RTX 5070,
32 GB RAM, Vulkan 1.4. PPSA03130 is Sniper Ghost Warrior Contracts 2,
version 01.004.000, ConceptId 10000888.

Observability caveat: this SharpEmu log is a summary log. It prints selected
startup traces and warnings, not a full HLE call list. Sysmodule IDs, HLE
return values for most calls and any save/dialog/network setup sequence are
not visible. Export names for the three non-libc NIDs below come from public
PS5 NID mappings.

## 1. Loader and modules

- `param.json`: title Sniper Ghost Warrior Contracts 2, title ID PPSA03130,
  version 01.004.000, ConceptId 10000888.
- `ampr` indexed the app0 content root: 148 files, 592 IDs in 9.8 ms.
- `eboot.bin`: base `0x800000000`, total image size `0x7FAF438`
  (133,887,032 bytes), entry `0x800000070`, ProcParam `0x8029FF118`,
  Gen5, 190,735 relocations, 574 unique imported NIDs.
  - Segments: Execute `0x800000000` (`0x231BB9C`), Read
    `0x80231C000` (`0x5154A4`), Read `0x802834000` (`0x1CB178`),
    RW `0x802A00000` (`0xE980` file / `0x5149B40` mem),
    RW `0x807B49B40` (`0x4658F8`).
  - TLS module 1: static size `0x28`, file size 0.
  - Initializers: preinit 0, init 1.
- `libc.prx`: base `0x8083A7000`, size `0x1462E8`, DT_INIT
  `0x8083A7010`, 1,896 relocations, 103 unique imported NIDs,
  5,138 runtime symbols. Its DT_INIT returned 0.
- Five optional PRXs were not loaded at boot because no loaded image named
  them as needed modules: `libSceFace.prx`, `libSceFaceTracker.prx`,
  `libSceJobManager.prx`, `libSceNpCppWebApi.prx`, `libScePfs.prx`.
  No `libSceNpEntitlementAccess.prx` load was logged in this run.
- Import setup: 677 import stubs, 141 LLE redirects into `libc.prx`
  and 53 guest stubs. `libc.prx` imports inside `eboot.bin` use 141 LLE
  redirects for libc functions.
- Windows loader work: red-zone patch for 76,867 eboot functions
  (8,527 sites, failed 0, 2,128.8 ms) and 3,162 libc functions;
  RDTSC/RDTSCP rewrite patched 23 and trapped 1; 101 TLS loads and
  160 TLS stores patched.

## 2. Timeline

| Time | Event |
|---|---|
| 01:33:37.769 | `param.json` loaded; eboot mapping starts |
| 01:33:40.270 | Eboot mapping and relocations complete; entry `0x800000070` |
| 01:33:40.521 | `libc.prx` mapping starts |
| 01:33:40.604 | `libc.prx` ready; optional PRX skip list logged |
| 01:33:40.989 | `libc.prx` DT_INIT starts at `0x8083A7010` |
| 01:33:41.230 | Process entry dispatch starts at `0x800000070` |
| 01:33:41.422 | `sceKernelMkdir` (`1-LFLmRFxxM`) returns `NOT_FOUND` once |
| 01:33:41.501 | `audio_out2.context-query-memory` trace, size `0x11640` |
| 01:33:41.974 | First guest RDTSC trap at `0x801EF72D8` |
| 01:33:43.291 | VideoOut splash hidden; 2560×1440 swapchain ready |
| 01:33:43.386 | VideoOut presented first frame (3840×2160) |
| 01:33:44.075 | Eight `sceNetSetsockopt` calls return `0x80410109` |
| 01:33:44.276 | First guest frame presented (`0x14047F0000`, 3840×2160) |
| 01:33:57.665 | First unresolved `sceNetSendto` call warnings start |
| 01:37:55–01:48:08 | Graphics/compute pipeline compiles and readbacks continue |
| 01:48:28.526 | Trophy unlock: `PPSA03130|5|4|First Payday` |
| 01:48:47.683 | Window closes; GPU pipeline cancels with fatal=0 |
| 01:48:50.420 | Game closed by the user |

## 3. Startup traces

The only HLE trace lines visible at entry are:

- `_init_env` (`bzQExy189ZI`) once.
- `atexit` (`8G2LB+A3rzg`) twice.
- `memset` once for `0x10100000` bytes (16.8 MB) at `0x1FDFF00000`.
- `__cxa_atexit` (`tsvEmnenz48`) 19 times during start-up, all returning 0.
- `__cxa_guard_acquire` (`3GPpjQdAMTw`) once, returning 1.
- `__cxa_guard_release` (`9rAeANT2tyE`) once, returning 0.

The log does not show the sysmodule-load sequence or dialog/save/entitlement
calls.

## 4. Threads

The log has 64 "Scheduled guest thread" lines. Most names are generic
`Thread-*`; the named threads are:

- `AK::IOThread`, `AK::BankManager`, `AK::EventManager`, `AK Suspended`
  (Wwise/Audiokinetic threads).
- 12 `CRI MPV Worker` threads.
- `ActivityEQThread`.

The thread entries are spread from 01:33:41.501 through 01:48:34.647.
The game uses Wwise and CRI middleware in addition to the engine threads.

## 5. GPU and presentation

- VideoOut: 2560×1440 host window/swapchain, guest buffers 3840×2160,
  HDR off, SDR output, vsync mailbox with 3 images and 2 frames in flight.
  The guest frame pacer limits slow frames to at least 250 ms
  (`SHARPEMU_MIN_GUEST_FPS=4`).
- Shader cache totals at close: 494 programs, 505 permutations, 505 compiles,
  526 graphics pipelines, 14 compute pipelines, 180 shader-data fallbacks,
  0 device-address programs.
- `agc.create_shader` trace lines: 596 (595 distinct headers; 298 type 4,
  298 type 5).
- Pipeline compilation logs: 17 "Graphics pipeline library compiled" lines;
  12 slow graphics-async creations and 3 slow compute-async creations;
  optimized pipeline replacement reached count 496.
- Pipeline binary cache: stored up to 512 entries, loaded up to 128 entries.
- Image readbacks: three 1920×1080 R8Unorm render targets, four 960×540
  R8Unorm render targets, one 1024×1024 R8Unorm render target, and eight
  64×64 R16G16B16A16Uint non-render-target images.
- Command stream at close: 53,846 submissions, 445,177 slices,
  558,281 blocked retries, outcome Cancelled, fatal 0.
- GPU memory at close: mapped 10,397, unmapped 7,140, 17,805,773 resolved
  faults, 0 declined faults, 10,397 content invalidations.

## 6. Audio

The log shows one audio trace at 01:33:41.501:
`audio_out2.context-query-memory out=0x7FFFD31FFA78 size=0x11640`.
The Wwise (`AK::*`) and 12 CRI MPV worker threads also start during boot.
No detailed AudioOut2/AJM call sequence is printed.

## 7. Tolerated errors and unresolved imports

- `sceKernelMkdir` (`1-LFLmRFxxM`) returned `ORBIS_GEN2_ERROR_NOT_FOUND`
  once at 01:33:41.422. Arguments: path pointer `0x7FFFF01FEE00`,
  mode `0x1FF`, `0x400`, 0. The game continued.
- `sceNetSetsockopt` (`2mKX2Spso7I`) was called 8 times at 01:33:44.075
  for descriptors `0x3E` through `0x44`; each returned
  `-2143223543` = `0x80410109`. The game continued.
- `sceNetSendto` (`gvD1greCu0A`) was unresolved in SharpEmu and called at
  least 50,000 times. The warnings increment at 1, 10,000, 20,000,
  30,000, 40,000 and 50,000 occurrences from 01:33:57.665 to 01:48:00.869.
  Arguments were descriptor `0x100`, sockaddr pointer, length 8,
  flags 0, buffer `0x1FF0451E08`, size `0x10`. SharpEmu returned a default
  result and the game continued.
- Streamline `NvLowLatencyVk.dll` failed to load and was unsigned; DLSS was
  still reported ready. This is a host upscaler warning, not a guest error.
- `libc.prx` ELF segments logged alignment-mismatch warnings; loading
  continued.

## 8. Current LayraPS5 state and ranked gaps

Current LayraPS5 Release evidence (Cycle 11): PPSA03130 executes about
2.1 million instructions, makes about 10,229 HLE calls, and stops on a guest
`ud2` at `0x80128db56` after `call 0x80231B1C0`. It reports zero GPU
submissions and zero frames. It does not reach the SharpEmu startup path
above yet.

| Rank | Area | SharpEmu reference | LayraPS5 current | Gap |
|---:|---|---|---|---|
| 1 | Retail GPU/AGC and shader pipeline | First frame about 2.2 s after entry; 53,846 submissions, 526 graphics + 14 compute pipelines, 505 shader compiles | AGC/Vulkan path exists for synthetic fixtures; no retail AGC HLE submission or shader pipeline reached on PPSA03130 | Missing / substantial partial; boot-blocking |
| 2 | AudioOut2 and Wwise/CRI audio | `audio_out2.context-query-memory` size `0x11640` at entry +0.27 s; Wwise and 12 CRI worker threads | Only legacy `libSceAudioOut`; no AudioOut2/AJM/ATRAC9 exports | Missing; likely boot-blocking when reached |
| 3 | Kernel file API breadth | `sceKernelMkdir` called at entry +0.19 s (returned NOT_FOUND); 148 app0 files indexed | Seven file exports (Open/Close/Stat/Fstat/Read/Lseek/Write); no mkdir/directory exports | Missing; potential blocker |
| 4 | Network socket APIs | `sceNetSetsockopt` 8 calls return `0x80410109`; `sceNetSendto` 50,000+ unresolved calls but game continues | NetPool/SSL/HTTP/Http2/NpWebApi2/Resolver pool shapes only; no socket exports | Missing; tolerated by reference at boot, not proven blocking |
| 5 | Trophy unlock | Unlocks `First Payday` after about 14 min; SharpEmu trophy service active | Only `sceNpTrophy2GetGameInfo` stub | Missing; needed for late gameplay/trophy behavior |
| 6 | Loader/multi-PRX behavior | Preloads `libc.prx` (5,138 symbols), skips five optional PRXs | Loader executes eboot and reaches initializers; PRX handling differs | Differ/partial; not the first observed blocker |

Notes for planning:

- SharpEmu itself lacks `sceNetSendto`, yet the game boots and reaches a
  trophy. Do not treat that missing socket export as the first boot blocker
  without Layra run evidence.
- The SharpEmu log proves the target startup sequence includes AudioOut2
  query memory early, a tolerated `sceKernelMkdir` failure, first frame at
  about 2.2 s after entry, extensive Agc shader/pipeline work, and a trophy
  unlock near 14 minutes.
- The log does not provide the sysmodule IDs or the full HLE call mix. Use
  Layra diagnostic traces for those details.

No implementation changes were made from this reference log.
